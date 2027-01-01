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

struct JITStats {
  uint64_t bitcode_modules_loaded = 0;
  uint64_t native_elf_modules_loaded = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  uint64_t symbols_resolved = 0;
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

  // Materializes all constructor-bearing modules in parallel across compile_threads,
  // populating `init_runner` with resolved constructor pointers in priority order.
  Error materializeConstructors(InitRunner* init_runner);

  // Looks up or lazily materializes `symbol_name`, returning its canonical address
  // (StubAddr for functions, data address for globals/vtables).
  Result<void*> lookupCanonical(std::string_view symbol_name);

  // Compiles a single replacement bitcode file for live hotswap (generation >= 2)
  // into a fresh orc::ResourceTracker with preserved globals bound to existing live addresses.
  Result<hotswap::CompiledSwapArtifact> compileModuleForSwap(
      const hotswap::SwapModuleInput& input,
      GenerationId new_generation,
      const std::unordered_map<std::string, void*>& preserved_globals);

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

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace llvmvm::jit
