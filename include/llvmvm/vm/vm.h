#pragma once

#include <memory>
#include <mutex>
#include <regex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/arena.h"
#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/control_server.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"
#include "llvmvm/index/manifest_reader.h"
#include "llvmvm/interp/interpreter.h"
#include "llvmvm/jit/init_runner.h"
#include "llvmvm/jit/jit_engine.h"
#include "llvmvm/jit/object_cache.h"
#include "llvmvm/jit/runtime_shims.h"

namespace llvmvm {

namespace jit {
class DemandCompiler;
}

// Top-level VM facade (`src/vm/`).
// Owns and coordinates VMArena, ManifestReader, TrampolineTable, MetadataStore,
// EpochReclaimer, RuntimeShims, ObjectCache, JITEngine (Tier 1), IRInterpreter (Tier 0),
// HotswapManager, ControlServer, and InitRunner, and implements ISwapBackend.
class LLVMVM : public hotswap::ISwapBackend {
 public:
  explicit LLVMVM(VMConfig cfg);
  ~LLVMVM() override;

  LLVMVM(const LLVMVM&) = delete;
  LLVMVM& operator=(const LLVMVM&) = delete;

  // Initializes arena, manifest/inputs, trampolines, shims, JIT/interpreter, control server,
  // and registers pthread_atfork hooks for Chromium Zygote safety.
  Error initialize();

  // Runs static constructors (.init_array / llvm.global_ctors) in priority order,
  // then invokes the guest entry point (`main(argc, argv)`) and returns its exit code.
  struct MainTimings {
    double ctor_load_ms = 0;
    double ctor_run_ms = 0;
    double guest_ms = 0;
  };
  Result<int> runMain(int argc, char** argv, MainTimings* timings = nullptr);

  // Cleanly runs guest __cxa_atexit handlers, stops control server, and releases resources.
  void shutdown();

  // Pre-main() test zygote warmset support:
  Result<jit::WarmsetPreloadStats> preloadWarmsetFile(const std::string& path);
  Result<jit::WarmsetPreloadStats> preloadWarmsetFiles(const std::vector<std::string>& paths);
  Result<jit::WarmsetPreloadStats> preloadWarmsetData(const jit::WarmsetData& ws);
  // FR-021 build-overlapped warmset preload fence & safe manifest reload:
  Result<size_t> setExcludedDirtyObjectsFromFile(const std::string& path);
  void clearExcludedDirtyObjects();
  bool isDirtyFenceActive() const { return dirty_fence_active_; }
  Error reloadManifest();
  uint64_t manifestReloadCount() const { return manifest_reload_count_; }
  // Convert a child's manifest IDs back to stable names, excluding test registrations.
  jit::WarmsetData descendantWarmset(const std::unordered_set<ModuleId>& modules) const;
  // Runs runtime-only static constructors once in a pre-main() zygote (excluding test
  // registration files), stamping their modules for --hotswap-on-stale and skipping them
  // in subsequent forked children's runMain().
  Error runRuntimeConstructorsCheckpoint();
  Error saveWarmsetFile(const std::string& path, size_t min_bitcode_modules = 1000) const;
  // Exports ONLY newly loaded non-test modules since `baseline_loaded` (O(delta)).
  // Writes `path` atomically if the delta has at least `min_new_modules` modules.
  Error saveWarmsetDeltaFile(const std::string& path,
                             const std::unordered_set<ModuleId>& baseline_loaded,
                             size_t min_new_modules) const;
  Error recordWarmsetToDir(const std::string& dir,
                           ProcessRole role_hint = ProcessRole::Standalone) const;
  void refreshDemandCompiler() const;
  bool isWarmsetStale() const;
  bool isManifestStale() const;
  std::vector<jit::StalePreloadedFile> collectStalePreloadedFiles() const;
  void updatePreloadedFileStamps(const std::vector<jit::PreloadedFileStamp>& updated);
  void appendDeferredSwapCtors(const std::vector<void (*)()>& ctors);
  void resetForForkedChild(std::vector<std::string> guest_argv, ProcessRole role);

  // Single-threaded zygote control: service requests in the caller's poll loop.
  Error startPassiveControlServer();
  int passiveControlListenFd() const;
  void handlePassiveControlClient(int timeout_ms = 1000);
  void stopPassiveControlServer();

  // ISwapBackend implementation (invoked by HotswapManager / ControlServer):
  Result<hotswap::ModuleMetadataExtract> inspectCandidateBitcode(
      const hotswap::SwapModuleInput& input) override;

  Result<std::vector<hotswap::ModuleMetadataExtract>> inspectAllCandidateSubModules(
      const hotswap::SwapModuleInput& input) override;

  Result<hotswap::CompiledSwapArtifact> compileSwapCandidate(
      const hotswap::SwapModuleInput& input,
      GenerationId new_generation,
      const std::unordered_map<std::string, void*>& preserved_globals,
      std::optional<Tier> target_tier) override;

  std::vector<Result<hotswap::CompiledSwapArtifact>> compileSwapCandidatesBatch(
      const std::vector<hotswap::SwapCompileCandidateRequest>& requests,
      bool parallel = true) override;

  Result<void*> materializeSymbolForTier(std::string_view canonical_name,
                                         Tier target_tier) override;

  void reclaimGeneration(hotswap::GenerationResourceHandle handle) override;

  // Accessors for testing & inspection
  const VMConfig& config() const { return cfg_; }
  const index::ManifestReader& manifest() const { return *manifest_; }
  hotswap::MetadataStore& metadata() { return *metadata_; }
  hotswap::HotswapManager& hotswap() { return *hotswap_; }
  hotswap::TrampolineTable& trampolines() { return *trampolines_; }
  jit::JITEngine& jit() { return *jit_; }
  interp::IRInterpreter& interpreter() { return *interp_; }
  hotswap::ControlServer* controlServer() { return control_.get(); }

 private:
  std::unique_ptr<hotswap::ControlServer> makeControlServer();
  Error prepareManifest();
  Error loadExternalLibraries();
  Error materializeModuleTier0(ModuleId id);
  Error materializeModuleForActivePolicy(ModuleId id);
  void* resolveGuestOrExternalSymbol(std::string_view name);
  bool matchesInterpretFilter(std::string_view symbol_name) const;
  std::string resolveModuleIdForSwap(
      const hotswap::SwapModuleInput& input,
      const hotswap::ModuleMetadataExtract& extract) const;
  std::string resolveModuleSourceFile(const index::ModuleDescriptor& desc,
                                      bool* is_overlay_out = nullptr) const;
  void handleTierUpRequest(std::string_view canonical_name,
                           const std::string& module_id);

  void registerAtForkHooks();
  static void atForkPrepare();
  static void atForkParent();
  static void atForkChild();

  VMConfig cfg_;
  bool initialized_ = false;
  std::string temp_manifest_path_;  // Auto-generated manifest when invoked on raw .bc/.ll files
  bool manifest_stat_valid_ = false;
  int64_t manifest_mtime_sec_ = 0;
  int64_t manifest_mtime_nsec_ = 0;
  int64_t manifest_file_size_ = 0;

  std::optional<std::regex> interpret_filter_re_;

  std::unique_ptr<VMArena> arena_;
  std::unique_ptr<index::ManifestReader> manifest_;
  std::unique_ptr<hotswap::TrampolineTable> trampolines_;
  std::unique_ptr<hotswap::MetadataStore> metadata_;
  std::unique_ptr<hotswap::EpochReclaimer> reclaimer_;
  std::unique_ptr<jit::RuntimeShims> shims_;
  std::unique_ptr<jit::ObjectCache> cache_;
  std::unique_ptr<jit::InitRunner> init_runner_;
  std::unique_ptr<jit::DemandCompiler> demand_compiler_;
  std::unique_ptr<jit::JITEngine> jit_;
  std::unique_ptr<interp::IRInterpreter> interp_;
  std::unique_ptr<hotswap::HotswapManager> hotswap_;
  std::unique_ptr<hotswap::ControlServer> control_;
  bool passive_control_ = false;
  bool dirty_fence_active_ = false;
  uint64_t manifest_reload_count_ = 0;
  jit::WarmsetData deferred_overlapped_warmset_;
  std::vector<void (*)()> deferred_swap_ctors_;
  std::unordered_set<ModuleId> checkpointed_ctor_modules_;

  mutable std::mutex vm_mu_;
  std::unordered_set<ModuleId> tier0_loaded_modules_;
  std::unordered_set<hotswap::GenerationResourceHandle> tier0_resource_handles_;
  std::unordered_map<std::string, std::string> module_id_to_file_path_;
  std::unordered_map<std::string, uint32_t> module_id_to_sub_index_;
  std::unordered_map<std::string, std::pair<GenerationId, void*>> tier1_body_cache_;
};

}  // namespace llvmvm
