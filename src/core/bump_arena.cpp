#include "llvmvm/core/bump_arena.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <new>

namespace llvmvm {

namespace {

size_t pageSize() {
  static const size_t size = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
  return size;
}

}  // namespace

BumpArena::~BumpArena() {
  for (const Block& b : blocks_) ::munmap(b.base, b.size);
}

char* BumpArena::mapBlock(size_t size) {
  blocks_.reserve(blocks_.size() + 1);  // So that recording the block can't throw.
  void* p = ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) throw std::bad_alloc();
  blocks_.push_back({static_cast<char*>(p), size});
  reserved_ += size;
  return blocks_.back().base;
}

void* BumpArena::allocate(size_t size, size_t align) {
  const size_t page = pageSize();
  size = std::max<size_t>(size, 1);
  if (align == 0 || (align & (align - 1)) != 0 || align > page || size > SIZE_MAX / 2) {
    throw std::bad_alloc();
  }
  const size_t pad = (align - reinterpret_cast<uintptr_t>(cur_) % align) % align;
  if (pad + size > static_cast<size_t>(end_ - cur_)) {
    if (size > next_block_ / 4) {
      // Give large allocations their own pages and keep filling the current block.
      used_ += size;
      return mapBlock((size + page - 1) & ~(page - 1));
    }
    cur_ = mapBlock(next_block_);
    end_ = cur_ + next_block_;
    next_block_ = std::min(next_block_ * 2, kMaxBlock);
    used_ += size;
    char* p = cur_;  // Page-aligned
    cur_ += size;
    return p;
  }
  char* p = cur_ + pad;
  cur_ = p + size;
  used_ += pad + size;
  return p;
}

std::string_view BumpArena::copyString(std::string_view s) {
  char* p = allocateArray<char>(s.size() + 1);  // Zeroed, so already terminated
  if (!s.empty()) std::memcpy(p, s.data(), s.size());
  return {p, s.size()};
}

}  // namespace llvmvm
