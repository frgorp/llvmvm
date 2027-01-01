#include "llvmvm/jit/init_runner.h"

#include <unistd.h>

#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

#include "llvmvm/jit/runtime_shims.h"

extern char** environ;

namespace llvmvm::jit {

void InitRunner::addConstructor(CtorRecord rec) {
  pending_.push_back(std::move(rec));
}

Error InitRunner::runPendingConstructors(
    const std::function<void*(const std::string&)>& resolver) {
  if (pending_.empty()) return Error::success();

  // Take ownership so any constructor that somehow queues additional entries
  // won't invalidate our iteration.
  std::vector<CtorRecord> batch = std::move(pending_);
  pending_.clear();

  // Strict ELF / Itanium priority order: ascending priority, then ascending link_order.
  std::stable_sort(batch.begin(), batch.end(),
                   [](const CtorRecord& a, const CtorRecord& b) {
                     return std::tie(a.priority, a.link_order) <
                            std::tie(b.priority, b.link_order);
                   });

  // Prepare Linux ELF `.init_array` arguments (argc, argv, environ) in rdi/rsi/rdx:
  // harmless for 0-arg C++ static constructors on x86_64 SysV ABI and required by
  // Rust `std`'s `ARGV_INIT_ARRAY::init_wrapper(int argc, char** argv, char** envp)`!
  std::vector<std::string> owned_argv;
  if (RuntimeShims* shims = RuntimeShims::activeInstance();
      shims && !shims->guestArgv().empty()) {
    owned_argv = shims->guestArgv();
  } else {
    owned_argv.push_back("llvmvm");
  }
  std::vector<char*> argv_ptrs;
  argv_ptrs.reserve(owned_argv.size() + 1);
  for (auto& s : owned_argv) argv_ptrs.push_back(s.data());
  argv_ptrs.push_back(nullptr);
  const int init_argc = static_cast<int>(owned_argv.size());
  char** const init_argv = argv_ptrs.data();
  char** const init_envp = ::environ;

  using ElfInitFn = void (*)(int, char**, char**);

  for (auto& rec : batch) {
    if (!rec.symbol_name.empty() && executed_symbols_.count(rec.symbol_name)) {
      continue;
    }

    void (*fn)() = rec.fn_ptr;
    if (!fn && !rec.symbol_name.empty() && resolver) {
      void* addr = resolver(rec.symbol_name);
      if (!addr) {
        return Error::make(ErrorCode::LinkError,
                           "InitRunner: failed to resolve constructor symbol '" +
                               rec.symbol_name + "'");
      }
      fn = reinterpret_cast<void (*)()>(addr);
    }
    if (!fn) continue;

    void* raw_fn = reinterpret_cast<void*>(fn);
    if (executed_ptrs_.count(raw_fn)) {
      if (!rec.symbol_name.empty()) executed_symbols_.insert(rec.symbol_name);
      continue;
    }

    executed_ptrs_.insert(raw_fn);
    if (!rec.symbol_name.empty()) executed_symbols_.insert(rec.symbol_name);

    auto init_fn = reinterpret_cast<ElfInitFn>(raw_fn);
    init_fn(init_argc, init_argv, init_envp);
    ++executed_count_;
  }

  return Error::success();
}

void InitRunner::runHotswapConstructors(const std::vector<void (*)()>& ctors) {
  for (auto fn : ctors) {
    if (fn) fn();
  }
}

}  // namespace llvmvm::jit
