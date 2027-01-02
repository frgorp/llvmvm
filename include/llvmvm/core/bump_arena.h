#pragma once

#include <cstddef>
#include <string_view>
#include <type_traits>
#include <vector>

namespace llvmvm {

// Monotonic allocator for data that is written once and then lives as long as the arena.
//
// Packing such data densely, away from the general heap, means no per-object malloc() overhead and
// that forked children keep sharing its pages: nothing that is later modified or freed sits next to
// it. Memory comes zeroed straight from the kernel, and individual allocations can't be freed.
//
// Not thread-safe. Callers must hold their own lock, including across fork().
class BumpArena {
 public:
  // Blocks double in size up to kMaxBlock, which stays below the 2 MiB transparent huge page size
  // so that processes with little data don't pay for a whole huge page.
  static constexpr size_t kMinBlock = 64 * 1024;
  static constexpr size_t kMaxBlock = 1024 * 1024;

  BumpArena() = default;
  ~BumpArena();

  BumpArena(const BumpArena&) = delete;
  BumpArena& operator=(const BumpArena&) = delete;

  // Returns zeroed memory. `align` must be a power of two no larger than a page. Throws
  // std::bad_alloc if the kernel refuses more memory.
  void* allocate(size_t size, size_t align = alignof(std::max_align_t));

  // The arena never runs destructors.
  template <typename T>
    requires std::is_trivially_destructible_v<T>
  T* allocateArray(size_t count) {
    return static_cast<T*>(allocate(count * sizeof(T), alignof(T)));
  }

  // The copy is NUL-terminated.
  std::string_view copyString(std::string_view s);

  size_t bytesUsed() const { return used_; }          // Including alignment padding
  size_t bytesReserved() const { return reserved_; }  // Address space; touched lazily

 private:
  struct Block {
    char* base;
    size_t size;
  };
  char* mapBlock(size_t size);

  std::vector<Block> blocks_;
  char* cur_ = nullptr;
  char* end_ = nullptr;
  size_t next_block_ = kMinBlock;
  size_t used_ = 0;
  size_t reserved_ = 0;
};

}  // namespace llvmvm
