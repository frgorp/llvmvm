#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/arena.h"
#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"
#include "llvmvm/index/manifest_reader.h"
#include "llvmvm/jit/init_runner.h"
#include "llvmvm/jit/object_cache.h"
#include "llvmvm/jit/runtime_shims.h"

namespace llvmvm::jit {

class DemandCompiler;
class DescendantModuleTracker;
class SymbolRegistry;

// Module counts by how their code was generated.
struct CodegenTierCounts {
  uint64_t post_link = 0;  // kPostLinkOptTag: post-link IR optimizations + O2 codegen
  uint64_t o1 = 0;
  uint64_t o0 = 0;
  uint64_t other = 0;      // Explicit --opt=2 or --opt=3
};

struct JITStats {
  uint64_t bitcode_modules_loaded = 0;
  uint64_t native_elf_modules_loaded = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  CodegenTierCounts cache_hits_by_tier;
  CodegenTierCounts compiled_by_tier;
  uint64_t symbols_resolved = 0;
  uint64_t deferred_meta_modules = 0;
  uint64_t deferred_meta_symbols = 0;
};

struct SwapCompileTimings {
  double read_ms = 0.0;
  double load_ms = 0.0;
  double meta_ms = 0.0;
  double passes_ms = 0.0;
  double codegen_ms = 0.0;
  double normalize_ms = 0.0;
  double jitlink_ms = 0.0;
  double lookup_ms = 0.0;
  double total_ms = 0.0;
};

// Names of the modules and functions a previous run actually used. Names are stable across
// rebuilds, so a slightly outdated warmset stays usable (unknown entries are skipped).
struct WarmsetData {
  std::vector<std::string> module_canonical_ids;
  std::vector<std::string> resolved_symbols;
};

struct PreloadedFileStamp {
  std::string path;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = -1;  // Negative if the file could not be stat'ed.
  bool operator==(const PreloadedFileStamp&) const = default;
  static PreloadedFileStamp read(std::string path);
};

struct StalePreloadedFile {
  std::string path;
  PreloadedFileStamp old_stamp;
  PreloadedFileStamp new_stamp;
  bool missing = false;
};

struct WarmsetPreloadStats {
  size_t requested_modules = 0;
  size_t matched_modules = 0;       // Requested modules present in the current manifest
  size_t materialized_modules = 0;  // Matched modules whose LinkGraph was added
  size_t linked_modules = 0;        // Loaded modules emitted to SymbolState::Ready
  size_t upgraded_slots = 0;        // Trampoline slots now bypassing their lazy stub
  size_t excluded_modules = 0;      // Modules fenced off by --exclude-dirty
  size_t skipped_errors = 0;        // Modules/symbols skipped because they failed or vanished
  double elapsed_ms = 0.0;
};

struct PrewarmCacheOptions {
  uint8_t opt_level = 2;  // 2 = post-link optimized tier, 1 = plain O1 codegen
  uint32_t threads = 0;   // 0 = one per CPU
  size_t limit = 0;       // Compile at most this many modules (0 = all)
};

struct PrewarmCacheStats {
  size_t selected = 0;  // Bitcode modules considered
  size_t unknown = 0;   // Warmset entries missing from the manifest
  size_t cached = 0;    // Already in the cache at this tier
  size_t compiled = 0;
  size_t failed = 0;
  size_t remaining = 0;  // Left for a later run because of `limit`
  double elapsed_ms = 0.0;
};

struct SwapCompileRequest {
  hotswap::SwapModuleInput input;
  GenerationId new_generation = 2;
  std::unordered_map<std::string, void*> preserved_globals;
  int8_t codegen_opt_level = -1;  // -1 = default FastISel (0), or LLVMVM_SWAP_OPT env override
};

// Tier 1 Lazy ORC JIT + JITLink x86_64 ELF execution engine:
// - Allocates JIT code/data inside VMArena's 2 GiB contiguous slab (guarantees +-2 GiB PC32)
// - Registers DWARF .eh_frame via JITLink EHFrameRegistrationPlugin (C++ exceptions)
// - Normalizes native ELF .o SHT_CREL -> SHT_RELA before JITLink (Chromium asm compatibility)
// - Handles EmulatedTLS (bitcode) + JITLink native ELF TLS plugin (native .o)
// - Shares lock-free ObjectCache (.o + .meta sidecars) across all Chrome subprocesses
// - Publishes canonical function symbols pointing to TrampolineTable::getStubAddr(slot)
class JITEngine {
 public:
  // Optional callback invoked when a function should be bound to Tier 0 (e.g. --interpret regex).
  using Tier0ClosureProvider =
      std::function<void*(std::string_view canonical_name, const std::string& module_id)>;

  JITEngine(const VMConfig& cfg,
            VMArena* arena,
            const index::ManifestReader* manifest,
            hotswap::TrampolineTable* trampolines,
            hotswap::MetadataStore* metadata,
            ObjectCache* cache,
            RuntimeShims* shims);
  ~JITEngine();

  JITEngine(const JITEngine&) = delete;
  JITEngine& operator=(const JITEngine&) = delete;

  Error initialize();

  void setTier0ClosureProvider(Tier0ClosureProvider provider);

  // Materializes a manifest module (bitcode via cache/compile, or native ELF via SHT_CREL->RELA)
  // into the guest ORC JITDylib, wiring trampolines, globals, and ctors.
  Error materializeModule(ModuleId module_id);

  // Materializes constructor-bearing modules in parallel across compile_threads,
  // populating `init_runner` with resolved constructor pointers in priority order.
  // When `allowed_ctor_modules` is non-null, only ctor modules present in that set
  // are materialized and registered (used for selective test-constructor pruning).
  Error materializeConstructors(
      InitRunner* init_runner,
      const std::unordered_set<ModuleId>* allowed_ctor_modules = nullptr);

  // Looks up or lazily materializes `symbol_name`, returning its canonical address
  // (StubAddr for functions, data address for globals/vtables).
  Result<void*> lookupCanonical(std::string_view symbol_name);

  // Compiles a single replacement bitcode file for live hotswap (generation >= 2)
  // into a fresh orc::ResourceTracker with preserved globals bound to existing live addresses.
  // Defaults to FastISel (codegen_opt_level = 0) for minimal swap latency; pass >= 0 to
  // override or set LLVMVM_SWAP_OPT in the environment.
  Result<hotswap::CompiledSwapArtifact> compileModuleForSwap(
      const hotswap::SwapModuleInput& input,
      GenerationId new_generation,
      const std::unordered_map<std::string, void*>& preserved_globals,
      int8_t codegen_opt_level = -1,
      SwapCompileTimings* timings_out = nullptr);

  // Compiles multiple replacement bitcode modules in parallel (parse + metadata + IR passes
  // + X86 FastISel CodeGen + ELF normalization run concurrently across worker threads), then
  // links each module into guest_jd_ and waits for every winning symbol to reach Ready.
  std::vector<Result<hotswap::CompiledSwapArtifact>> compileModulesForSwapBatch(
      const std::vector<SwapCompileRequest>& requests,
      std::vector<SwapCompileTimings>* timings_out = nullptr,
      bool parallel = true);

  // Lazy `.meta` hydration (keeps warm startup free of full MetadataStore deserialization):
  // When enabled, cached gen-1 modules load only trampoline bindings & ctors at boot and
  // defer full `.meta` registration + live symbol binding replay until hydrated on demand.
  void setLazyMetadataHydration(bool enabled);
  void setDeferredMetadataCountCallback(
      std::function<void(size_t extra_modules, size_t extra_symbols)> cb);
  void hydrateModuleMetadata(std::string_view module_or_source);
  void hydrateAllMetadata();
  std::pair<size_t, size_t> deferredMetadataCounts() const;

  // Compiles the modules of `cfg.manifest_path` (only those in `ws`, if given) into the
  // ObjectCache without loading them. Skips cached modules, so it can be rerun to resume.
  // Processes that already loaded a module keep the code they have.
  static Result<PrewarmCacheStats> prewarmObjectCache(const VMConfig& cfg,
                                                      const WarmsetData* ws,
                                                      const PrewarmCacheOptions& opts);

  // Captures the currently loaded modules and the lazy functions resolved on demand. Modules
  // whose manifest file path satisfies `skip_file` (and their functions) are omitted, as are
  // functions that preloadWarmset() binds anyway because their module is listed.
  WarmsetData exportWarmset(
      const std::function<bool(std::string_view file_path)>& skip_file = {}) const;

  // Snapshots all currently loaded ModuleIds and exports ONLY modules loaded since
  // `baseline_loaded` (O(delta) for --auto-grow-warmset).
  std::unordered_set<ModuleId> snapshotLoadedModuleIds() const;
  WarmsetData exportWarmsetDelta(
      const std::unordered_set<ModuleId>& baseline_loaded,
      const std::function<bool(std::string_view file_path)>& skip_file = {}) const;

  // Loads, links, and relocates every known module in `ws` and points its trampoline slots
  // directly at the linked bodies, so children forked afterwards share the result
  // copy-on-write. Never runs guest constructors, never fails on stale entries, and joins all
  // of its worker threads before returning. Call before fork() with no guest code running.
  WarmsetPreloadStats preloadWarmset(const WarmsetData& ws);

  // Records file stamps for any currently loaded modules not yet tracked in preloaded_files_
  // (e.g. transitive modules pulled in by --checkpoint-after-ctors).
  void stampLoadedModules();

  // True if any source file loaded by preloadWarmset() changed or disappeared since.
  bool hasStalePreloadedFiles() const;
  // Snapshot all changed files before a swap. Commit only those exact stamps on success,
  // so a second rebuild during compilation remains visible to the next check.
  std::vector<StalePreloadedFile> collectStalePreloadedFiles() const;
  void updatePreloadedFileStamps(const std::vector<PreloadedFileStamp>& updated);
  // Base and overlay paths of all preloaded files. Overlay files may not exist yet.
  std::vector<std::string> preloadedFilePaths() const;

  // Reports every module this process loads from now on. Not owned. Inherited across fork().
  void setDescendantTracker(DescendantModuleTracker* tracker);
  // Recompiles out-of-date object files right before they are loaded. Not owned.
  void setDemandCompiler(DemandCompiler* compiler);

  // FR-021 build-overlapped warmset preload fence & safe in-place manifest reload:
  // Fences off manifest modules matching `dirty_rel_objs` (plus clean modules with direct
  // non-function dependencies on them) without polluting ORC with Failed symbols.
  size_t setExcludedDirtyObjects(const std::unordered_set<std::string>& dirty_rel_objs);
  void clearExcludedDirtyObjects();
  bool hasExcludedDirtyObjects() const;
  size_t excludedDirtyModuleCount() const;
  // Verifies all loaded/referenced ModuleIds preserve their canonical_id in `new_manifest`,
  // swaps manifest state in-place, and clears any active exclusion fence. Pre-fork only.
  Error reloadManifest(const index::ManifestReader* new_manifest,
                       const std::string& manifest_path);

  // Resolves a preloaded base or overlay object path back to its canonical module ID
  // (e.g. for `-g0` hotswaps of overlay or thin-archive `.o` files).
  std::optional<std::string> findModuleBySourcePath(
      std::string_view path,
      uint32_t sub_module_index = 0) const;

  // Reclaims an orc::ResourceTracker handle once EpochReclaimer proves quiescence.
  void reclaimResource(hotswap::GenerationResourceHandle handle);

  // Registers an absolute canonical symbol (e.g. Tier 0 function trampoline or host shim).
  Error defineAbsoluteSymbol(std::string_view name, void* addr);

  // Resolves a lazy-stubbed function slot on first call (invoked by __llvmvm_lazy_resolve_asm).
  void* resolveLazySlot(SlotId slot_id);

  // Pre-fork / post-fork hooks for Chromium Zygote safety.
  void lockForFork();
  void unlockAfterForkParent();
  void unlockAfterForkChild();

  JITStats stats() const;
  // Prints counters and timings to stderr if LLVMVM_PROFILE=1.
  void dumpProfile(const char* tag) const;

  // Address-to-symbol lookup for JIT code. Valid after initialize().
  SymbolRegistry& symbols() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace llvmvm::jit
