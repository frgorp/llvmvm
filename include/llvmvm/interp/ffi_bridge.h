#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/interp/value.h"

namespace llvm {
class CallBase;
class DataLayout;
class Function;
class FunctionType;
class Type;
}  // namespace llvm

namespace llvmvm::interp {

// Optional per-argument ABI attributes (byval/sret/signext/zeroext) for opaque-pointer IR.
struct FFIParamAttr {
  const llvm::Type* byval_type = nullptr;
  const llvm::Type* sret_type = nullptr;
  uint32_t byval_align = 0;
  bool sign_ext = false;
  bool zero_ext = false;
};

// Bidirectional x86_64 SysV ABI bridge powered by libffi:
// 1. Tier 0 -> Tier 1 / Native C/C++: marshals InterpValue args via ffi_call (incl. varargs,
//    structs-by-value, byval, sret, i128, and vectors).
// 2. Tier 1 / Native -> Tier 0: allocates executable ffi_closure trampolines whose address can be
//    stored directly in TrampolineTable::setTarget(slot, closure_addr) so JIT code, vtables,
//    and C callbacks (e.g. qsort) invoke the Tier 0 IRInterpreter transparently!
class FFIBridge {
 public:
  using InterpretedInvokeFn =
      std::function<Result<InterpValue>(const std::vector<InterpValue>& args)>;

  FFIBridge();
  ~FFIBridge();

  FFIBridge(const FFIBridge&) = delete;
  FFIBridge& operator=(const FFIBridge&) = delete;

  // Calls a native / Tier 1 / Trampoline function pointer from Tier 0.
  Result<InterpValue> callNative(void* fn_ptr,
                                 const llvm::FunctionType* fn_type,
                                 const llvm::DataLayout& dl,
                                 const std::vector<InterpValue>& args);

  // Full ABI-aware overload using CallBase (extracts byval, sret, signext, and exact vararg types).
  Result<InterpValue> callNative(void* fn_ptr,
                                 const llvm::CallBase* call_site,
                                 const llvm::DataLayout& dl,
                                 const std::vector<InterpValue>& args);

  // Full ABI-aware overload using an llvm::Function declaration/definition.
  Result<InterpValue> callNative(void* fn_ptr,
                                 const llvm::Function* fn,
                                 const llvm::DataLayout& dl,
                                 const std::vector<InterpValue>& args);

  // Creates an executable x86_64 SysV ABI closure that invokes `callback` when called
  // from native/JIT code. Returned pointer stays valid for the lifetime of FFIBridge
  // (or until destroyClosure is called).
  Result<void*> createClosure(const llvm::FunctionType* fn_type,
                              const llvm::DataLayout& dl,
                              InterpretedInvokeFn callback);

  // Full ABI-aware closure creation honoring Function parameter attributes (byval, sret, signext).
  Result<void*> createClosure(const llvm::Function* fn,
                              const llvm::DataLayout& dl,
                              InterpretedInvokeFn callback);

  void destroyClosure(void* closure_code_ptr);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace llvmvm::interp
