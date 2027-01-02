#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include <llvm/ExecutionEngine/Orc/SymbolStringPool.h>

#include "llvmvm/core/bump_arena.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/trampoline_table.h"

namespace llvmvm::jit {

// Maps JIT code addresses back to functions, for crash backtraces, dladdr(),
// backtrace_symbols(), perf maps, and the `symbolize` control RPC.
//
// Each linked module contributes one immutable, address-sorted symbol table. Tables are indexed by
// 64 KiB buckets of the JIT slab: adding one is O(1) (a flat sorted array would have to be copied
// for each of the 15k+ modules in a large program), and a lookup walks the few tables sharing a
// bucket, then binary searches. Lookups take no locks and never allocate.
//
// Each table is a single allocation. Tables of the initial program live in a BumpArena, densely
// packed and never modified, so forked children share them. Hotswapped generations can be dropped
// again and use the heap; they are freed only once no lookup is running. Symbol names are not
// copied: they stay in the SymbolStringPool, which needs them anyway.
class SymbolRegistry {
 public:
  struct Symbol {
    llvm::orc::SymbolStringPtr name;  // Shared with the SymbolStringPool (zero copy).
    uint32_t offset = 0;              // From the table's start address.
    uint32_t size = 0;
  };

  // Views are valid only while the ReadGuard used for the lookup is alive.
  struct Match {
    std::string_view symbol;  // Linker-level name, without module prefix or generation suffix.
    std::string_view module;
    uint64_t start = 0;
    uint64_t size = 0;
    uint64_t table_start = 0;
    GenerationId generation = 1;
  };

  struct SymbolInfo {
    std::string symbol;
    std::string demangled;
    std::string module;
    uint64_t start = 0;
    uint64_t size = 0;
    uint64_t base = 0;
    GenerationId generation = 1;
  };

  // NUL-terminated strings that stay valid for the process lifetime, as dladdr() requires.
  struct StableSymbol {
    const char* symbol = nullptr;
    const char* module = nullptr;
    void* start = nullptr;
    void* base = nullptr;
    size_t size = 0;
  };

  using TableId = uint64_t;  // 0 = none

  // Describes the function behind a trampoline slot. A guest's `&func` is the address of a stub,
  // not of the body, and the body may not be linked yet.
  struct StubTarget {
    std::string symbol;
    std::string module;
  };
  using StubTargetFn = std::function<std::optional<StubTarget>(SlotId)>;

  SymbolRegistry(uint64_t slab_base, size_t slab_size,
                 const hotswap::TrampolineTable* trampolines = nullptr,
                 StubTargetFn stub_target = {});
  ~SymbolRegistry();

  SymbolRegistry(const SymbolRegistry&) = delete;
  SymbolRegistry& operator=(const SymbolRegistry&) = delete;

  // Process-wide instance used by signal handlers and C-ABI shims (null when no VM is active).
  static SymbolRegistry* active() { return active_.load(std::memory_order_acquire); }
  static void setActive(SymbolRegistry* r) { active_.store(r, std::memory_order_release); }

  // Registers the code range [start, end) before it can execute. `resource` groups the tables of
  // one hotswap generation so they can be dropped together (0 = part of the initial program).
  TableId add(std::string_view module_id, GenerationId generation, uint64_t start, uint64_t end,
              std::vector<Symbol> symbols, uint64_t resource);
  void remove(TableId id);
  void removeResource(uint64_t resource);

  // Keeps tables found by lookupAsyncSignalSafe() alive. Async-signal-safe.
  class ReadGuard {
   public:
    explicit ReadGuard(SymbolRegistry& r) : r_(r) { r_.readers_.fetch_add(1); }
    ~ReadGuard() { r_.readers_.fetch_sub(1); }
    ReadGuard(const ReadGuard&) = delete;
    ReadGuard& operator=(const ReadGuard&) = delete;

   private:
    SymbolRegistry& r_;
  };
  bool lookupAsyncSignalSafe(uintptr_t pc, const ReadGuard&, Match* out) const;

  // Both also resolve trampoline stub addresses.
  std::optional<SymbolInfo> lookup(uintptr_t pc);
  std::optional<StableSymbol> lookupStable(uintptr_t pc);

  // Appends every current and future symbol to /tmp/perf-<pid>.map. Each forked child writes its
  // own file, and silently stops if a sandbox denies it access.
  void enablePerfMap();

  // Hold across fork() so a child never inherits a locked registry.
  void lockForFork();
  void unlockAfterForkParent();
  void unlockAfterForkChild();

  size_t tableCount() const;
  size_t symbolCount() const;

 private:
  struct Table;
  struct Node;
  static constexpr unsigned kBucketShift = 16;

  const Table* findTable(uintptr_t pc) const;
  const char* internLocked(std::string_view s);
  static void destroy(Table* table);
  void unlinkLocked(Table* table);
  void freeRetiredLocked();
  void writePerfMapLocked(const Table& t);
  std::optional<SymbolInfo> find(uintptr_t pc);  // Without `demangled`
  std::optional<SymbolInfo> findStub(uintptr_t pc);

  static std::atomic<SymbolRegistry*> active_;

  const uint64_t slab_base_;
  const size_t slab_size_;
  const hotswap::TrampolineTable* const trampolines_;
  const StubTargetFn stub_target_;
  BumpArena arena_;  // Guarded by mu_, like everything below except where noted.
  std::atomic<Node*>* buckets_ = nullptr;  // Written under mu_, read without.
  std::atomic<uint32_t> readers_{0};

  mutable std::mutex mu_;
  std::vector<Table*> tables_;  // Indexed by TableId - 1; null once removed.
  std::vector<Table*> retired_tables_;
  size_t live_tables_ = 0;
  size_t live_symbols_ = 0;
  bool perf_map_ = false;

  mutable std::mutex intern_mu_;
  BumpArena interned_text_;
  std::unordered_set<std::string_view> interned_;  // Views into interned_text_
};

// Demangles `name` into `out` (always NUL-terminated) without allocating. Covers nested names,
// templates (arguments are elided), constructors, destructors, operators, and lambdas; prints
// anything else unchanged. Returns the number of bytes written. Async-signal-safe.
size_t demangleAsyncSignalSafe(std::string_view name, char* out, size_t out_size);

}  // namespace llvmvm::jit
