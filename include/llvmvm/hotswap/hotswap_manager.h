#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"

namespace llvmvm::hotswap {

struct CodeRange {
  uintptr_t start = 0;
  uintptr_t end = 0;
};

// Opaque handle representing a generation's allocated JIT/Interp resources (e.g. orc::ResourceTracker).
using GenerationResourceHandle = uint64_t;
inline constexpr GenerationResourceHandle kInvalidResourceHandle = 0;

struct RetiredGeneration {
  std::string module_id;
  GenerationId generation = 0;
  EpochId retire_epoch = 0;
  GenerationResourceHandle resource_handle = kInvalidResourceHandle;
  std::vector<CodeRange> code_ranges;
  size_t approx_bytes = 0;
  // Snapshot of (slot, impl_addr, tier) so O(1) rollback can restore this generation.
  std::vector<std::tuple<SlotId, void*, Tier>> slot_snapshot;
};

// Epoch & quiescent-state reclaimer:
// - Tier 0 frames use exact RAII atomic refcounting (Tier0FrameGuard).
// - Tier 1 native code defaults to Pinned mode (safest + O(1) rollback) and supports
//   active quiescent stack scanning via SIGRTMIN+5 (avoiding Chrome/V8 signals).
class EpochReclaimer {
 public:
  using ReclaimFn = std::function<void(GenerationResourceHandle)>;

  explicit EpochReclaimer(ReclaimMode mode = ReclaimMode::Pinned,
                          size_t budget_bytes = 256ULL * 1024 * 1024);
  ~EpochReclaimer();

  void setReclaimCallback(ReclaimFn fn);
  void setMode(ReclaimMode mode);

  EpochId currentEpoch() const { return epoch_.load(std::memory_order_acquire); }
  EpochId advanceEpoch() { return epoch_.fetch_add(1, std::memory_order_acq_rel) + 1; }

  // RAII guard entered by Tier 0 interpreter frames to track active execution per generation.
  class Tier0FrameGuard {
   public:
    Tier0FrameGuard(EpochReclaimer* reclaimer, GenerationResourceHandle handle);
    ~Tier0FrameGuard();
    Tier0FrameGuard(const Tier0FrameGuard&) = delete;
    Tier0FrameGuard& operator=(const Tier0FrameGuard&) = delete;

   private:
    EpochReclaimer* reclaimer_ = nullptr;
    GenerationResourceHandle handle_ = kInvalidResourceHandle;
  };

  void enterTier0Frame(GenerationResourceHandle handle);
  void leaveTier0Frame(GenerationResourceHandle handle);

  void retire(RetiredGeneration gen);

  // Finds a still-pinned retired generation for O(1) rollback (read-only peek).
  std::optional<RetiredGeneration> findGeneration(std::string_view module_id,
                                                  GenerationId generation) const;

  // Atomically pops a still-pinned retired generation to reactivate it during rollback
  // so tryReclaim() can never reclaim a generation that became live again.
  std::optional<RetiredGeneration> takeGeneration(std::string_view module_id,
                                                  GenerationId generation);

  // Attempts quiescent reclamation of retired generations (no-op in Pinned mode unless forced).
  size_t tryReclaim(bool force_scan = false);

  size_t retiredCount() const;
  size_t retiredBytes() const;

 private:
  bool isQuiescentUnsafe(const RetiredGeneration& gen) const;
  uint32_t tier0ActiveCount(GenerationResourceHandle handle) const;

  ReclaimMode mode_;
  size_t budget_bytes_;
  std::atomic<EpochId> epoch_{0};

  mutable std::mutex mu_;
  mutable std::mutex tier0_mu_;
  ReclaimFn reclaim_fn_;
  std::vector<RetiredGeneration> retired_;
  std::unordered_map<GenerationResourceHandle, std::atomic<uint32_t>> tier0_active_;
};

struct SwapModuleInput {
  std::string module_id;       // Optional; auto-matched by source/symbols if empty
  std::string bitcode_path;    // Path to new .o / .bc / .ll file
  uint32_t sub_module_index = 0;
  bool pin_sub_module = false; // If false and sub_module_index == 0, auto-expand split-LTO sub-modules 1..K-1
};

struct SwapOptions {
  bool allow_state_reset = false;
  bool force_breaking = false;
  bool parallel_compile = true;     // Inspect & compile multi-module batches concurrently
  bool run_new_ctors = true;        // Set false in pre-main() zygote; returns deferred_new_ctors
  std::optional<Tier> target_tier;  // Force swapped functions to Tier 0 or Tier 1
  std::optional<uint8_t> codegen_opt_level;  // Optional override (0=FastISel, 1=Less, 2=Default)
};

// Per-phase millisecond timings for hotswap profiling & JSON-RPC diagnostics.
struct SwapTimings {
  double inspect_ms = 0.0;
  double validate_ms = 0.0;
  double compile_ms = 0.0;
  double commit_ms = 0.0;
  double total_ms = 0.0;
  // Optional fine-grained backend breakdown (populated by ISwapBackend / JITEngine).
  double load_ms = 0.0;
  double meta_ms = 0.0;
  double passes_ms = 0.0;
  double codegen_ms = 0.0;
  double jitlink_ms = 0.0;
  double lookup_ms = 0.0;
};

struct CompiledSwapArtifact {
  std::string module_id;
  GenerationId generation = 0;
  ModuleMetadataExtract metadata;
  // (canonical_symbol_name, new_impl_addr, tier)
  std::vector<std::tuple<std::string, void*, Tier>> compiled_functions;
  // (vtable_slot_addr, new_target_addr) for compatible derived override additions
  std::vector<std::pair<void**, void*>> vtable_patches;
  // Newly introduced static constructors to execute before flipping dispatch slots
  std::vector<void (*)()> new_ctors;
  std::vector<CodeRange> code_ranges;
  size_t approx_bytes = 0;
  GenerationResourceHandle resource_handle = kInvalidResourceHandle;
  SwapTimings timings;
};

struct SwapCompileCandidateRequest {
  SwapModuleInput input;
  GenerationId new_generation = 2;
  std::unordered_map<std::string, void*> preserved_globals;
  std::optional<Tier> target_tier;
  std::optional<uint8_t> codegen_opt_level;
};

// Dependency-inversion interface implemented by `LLVMVM` (wiring JITEngine + IRInterpreter)
// so `llvmvm_hotswap` has zero circular dependency on `llvmvm_jit` or `llvmvm_interp`.
class ISwapBackend {
 public:
  virtual ~ISwapBackend() = default;

  // Parses new bitcode and extracts ModuleMetadataExtract for validation before compilation.
  virtual Result<ModuleMetadataExtract> inspectCandidateBitcode(
      const SwapModuleInput& input) = 0;

  // Optional single-pass inspection returning all sub-modules in `input.bitcode_path`
  // (avoids re-parsing split-LTO .o files multiple times). Default probes 0..7 via
  // inspectCandidateBitcode().
  virtual Result<std::vector<ModuleMetadataExtract>> inspectAllCandidateSubModules(
      const SwapModuleInput& input);

  // Compiles (or registers in Tier 0) the new generation using preserved_globals so live
  // mutable globals/statics/vtables stay in place and RO constants are freshly versioned.
  virtual Result<CompiledSwapArtifact> compileSwapCandidate(
      const SwapModuleInput& input,
      GenerationId new_generation,
      const std::unordered_map<std::string, void*>& preserved_globals,
      std::optional<Tier> target_tier) = 0;

  // Compiles a batch of swap candidates so mutually referencing modules (such as
  // `-fsplit-lto-unit` `#0` code and `#1` vtables/RTTI) have all LinkGraphs added before
  // probing symbols. Default fallback invokes compileSwapCandidate() per item.
  virtual std::vector<Result<CompiledSwapArtifact>> compileSwapCandidatesBatch(
      const std::vector<SwapCompileCandidateRequest>& requests,
      bool parallel = true);

  // Switches a live symbol between Tier 0 and Tier 1, returning the new impl target pointer.
  virtual Result<void*> materializeSymbolForTier(std::string_view canonical_name,
                                                 Tier target_tier) = 0;

  // Releases a retired generation's resources once proven quiescent.
  virtual void reclaimGeneration(GenerationResourceHandle handle) = 0;
};

struct SwapResult {
  bool ok = false;
  EpochId new_epoch = 0;
  std::vector<std::string> swapped_modules;
  std::vector<std::string> swapped_symbols;
  // Populated when SwapOptions::run_new_ctors == false (pre-main() zygote swaps):
  // genuinely new static constructors deferred for post-fork execution in runMain().
  std::vector<void (*)()> deferred_new_ctors;
  std::vector<CompatibilityDiff> diagnostics;
  std::string error_message;
  SwapTimings timings;
};

class HotswapManager {
 public:
  HotswapManager(TrampolineTable* trampolines,
                 MetadataStore* metadata,
                 EpochReclaimer* reclaimer,
                 ISwapBackend* backend);
  ~HotswapManager() = default;

  // Atomically validates, compiles, runs new ctors, and swaps one or more modules.
  SwapResult swapModules(const std::vector<SwapModuleInput>& inputs,
                         const SwapOptions& opts = {});

  // O(1) atomic rollback of `module_id` to `target_generation` (0 = immediate previous).
  SwapResult rollbackModule(const std::string& module_id,
                            GenerationId target_generation = 0);

  // Dynamically switches matching live functions between Tier 0 and Tier 1.
  Result<size_t> setTierForPattern(const std::string& symbol_regex, Tier target_tier);

  // Triggers quiescent reclamation via the underlying EpochReclaimer.
  size_t tryReclaim(bool force_scan = false);

  EpochId currentEpoch() const { return reclaimer_->currentEpoch(); }
  uint64_t totalSwapCount() const { return swap_count_.load(std::memory_order_acquire); }

  // Locks exposed in canonical order for pthread_atfork safety.
  void lockForFork() { swap_mu_.lock(); }
  void unlockAfterFork() { swap_mu_.unlock(); }

 private:
  TrampolineTable* trampolines_;
  MetadataStore* metadata_;
  EpochReclaimer* reclaimer_;
  ISwapBackend* backend_;

  mutable std::mutex swap_mu_;
  std::atomic<uint64_t> swap_count_{0};
  // Tracks active generation resource handle & size per module_id for retirement on next swap.
  std::unordered_map<std::string, GenerationResourceHandle> active_resources_;
  std::unordered_map<std::string, std::vector<CodeRange>> active_code_ranges_;
  std::unordered_map<std::string, size_t> active_bytes_;
  // Also remembers slot->symbol mapping per module for rollback MetadataStore updates.
  std::unordered_map<SlotId, std::string> slot_to_symbol_;
};

}  // namespace llvmvm::hotswap
