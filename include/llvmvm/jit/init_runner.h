#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm::jit {

struct CtorRecord {
  uint32_t priority = 65535;
  uint32_t link_order = 0;
  ModuleId module_id = kInvalidModuleId;
  std::string symbol_name;
  void (*fn_ptr)() = nullptr;
};

// Executes guest static constructors (.init_array / .init_array.<prio> / llvm.global_ctors)
// in strict ELF/Itanium (priority ascending, link_order ascending) order before `main()`,
// and tracks executed constructors so live hotswaps only invoke newly added constructors.
class InitRunner {
 public:
  InitRunner() = default;
  ~InitRunner() = default;

  void addConstructor(CtorRecord rec);

  // Resolves any symbolic ctor names via `resolver`, sorts by (priority, link_order),
  // and invokes each unexecuted constructor exactly once.
  Error runPendingConstructors(
      const std::function<void*(const std::string&)>& resolver);

  // Directly invokes a list of newly introduced constructors during a live hotswap.
  static void runHotswapConstructors(const std::vector<void (*)()>& ctors);

  size_t executedCount() const { return executed_count_; }

 private:
  std::vector<CtorRecord> pending_;
  std::unordered_set<std::string> executed_symbols_;
  std::unordered_set<void*> executed_ptrs_;
  size_t executed_count_ = 0;
};

}  // namespace llvmvm::jit
