#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"
#include "llvmvm/hotswap/trampoline_table.h"
#include "llvmvm/interp/ffi_bridge.h"
#include "llvmvm/interp/value.h"

namespace llvm {
class Function;
class LLVMContext;
class Module;
}  // namespace llvm

namespace llvmvm::interp {

// Callback invoked when a Tier 0 function crosses `tier0_hot_threshold` under --tier=auto.
using TierUpCallback =
    std::function<void(std::string_view canonical_name, const std::string& module_id)>;

// Callback invoked when a Tier 0 function contains InlineAsm and requires Tier 1 compilation.
// Returns the native/Tier 1 function pointer to invoke via FFIBridge.
using InlineAsmFallbackCallback =
    std::function<Result<void*>(std::string_view canonical_name, const std::string& module_id)>;

// Callback to resolve external functions/globals (returns canonical address: StubAddr or data addr).
using SymbolAddressResolver = std::function<void*(std::string_view name)>;

// Full native LLVM 23 Tier 0 IR Interpreter:
// - Executes LLVM 23 opaque-pointer IR directly (alloca on native memory, GEP, atomics,
//   varargs, common LLVM intrinsics, exception invoke bridge)
// - Integrates with EpochReclaimer::Tier0FrameGuard for exact Tier 0 generation refcounting
// - Interoperates seamlessly with Tier 1 JIT & native .so/.S code via FFIBridge
// - Supports live IR instruction tracing (--trace-ir) and hotness-driven tier-up
class IRInterpreter {
 public:
  IRInterpreter(const VMConfig& cfg,
                hotswap::TrampolineTable* trampolines,
                hotswap::MetadataStore* metadata,
                hotswap::EpochReclaimer* reclaimer);
  ~IRInterpreter();

  IRInterpreter(const IRInterpreter&) = delete;
  IRInterpreter& operator=(const IRInterpreter&) = delete;

  void setSymbolResolver(SymbolAddressResolver resolver);
  void setTierUpCallback(TierUpCallback cb);
  void setInlineAsmFallbackCallback(InlineAsmFallbackCallback cb);
  void setTraceRegex(const std::string& regex_pattern);

  // Registers an LLVM 23 Module (owned by the interpreter under a generation resource handle)
  // and allocates libffi closures for its functions (or binds globals to `preserved_globals`).
  // Returns handle for retirement/reclamation plus (canonical_name, closure_addr) bindings.
  struct RegisteredModule {
    hotswap::GenerationResourceHandle resource_handle = hotswap::kInvalidResourceHandle;
    std::vector<std::pair<std::string, void*>> function_closures;
    std::vector<std::pair<std::string, void*>> allocated_globals;
    std::vector<std::pair<uint32_t, std::string>> ctors;
  };

  Result<RegisteredModule> registerModule(
      const std::string& module_id,
      std::unique_ptr<llvm::LLVMContext> ctx,
      std::unique_ptr<llvm::Module> mod,
      GenerationId generation,
      const std::unordered_map<std::string, void*>& preserved_globals = {});

  // Directly invokes a registered interpreted function by canonical name.
  Result<InterpValue> callFunction(std::string_view canonical_name,
                                   const std::vector<InterpValue>& args);

  // Returns the libffi closure pointer for an already-registered function (or nullptr).
  void* getClosureForFunction(std::string_view canonical_name) const;

  // Returns the allocated or preserved host address of a registered global (or nullptr).
  void* getGlobalAddress(std::string_view name) const;

  // Releases a retired interpreted module once EpochReclaimer proves zero active Tier 0 frames.
  void reclaimModule(hotswap::GenerationResourceHandle handle);

  FFIBridge& ffiBridge();

  uint64_t totalInstructionsExecuted() const;
  uint64_t totalCallsExecuted() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace llvmvm::interp
