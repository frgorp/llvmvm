#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm {

// Contiguous 2 GiB virtual address reservation ensuring all x86_64 PC-relative
// 32-bit relocations (R_X86_64_PC32, PLT32, GOTPCREL) between trampolines,
// dispatch slots, JIT code, and ROData remain strictly within +-2 GiB.
class VMArena {
 public:
  // x86_64 transparent huge page size. The reservation is aligned to it, so allocations with this
  // alignment can be backed by huge pages.
  static constexpr size_t kHugePageSize = 2 * 1024 * 1024;

  VMArena() = default;
  ~VMArena();

  VMArena(const VMArena&) = delete;
  VMArena& operator=(const VMArena&) = delete;

  // Reserves total_bytes of contiguous VA partitioned into:
  //   [0, trampoline_bytes)                             -> Trampoline RX region
  //   [trampoline_bytes, trampoline_bytes+dispatch_bytes) -> Dispatch RW region
  //   [trampoline_bytes+dispatch_bytes, total_bytes)    -> JIT Code/Data/ROData slab
  Error initialize(size_t total_bytes,
                   size_t trampoline_bytes,
                   size_t dispatch_bytes);

  void* base() const { return base_; }
  size_t totalSize() const { return total_bytes_; }

  uint8_t* trampolineBase() const { return trampoline_base_; }
  size_t trampolineSize() const { return trampoline_bytes_; }

  uint8_t* dispatchBase() const { return dispatch_base_; }
  size_t dispatchSize() const { return dispatch_bytes_; }

  uint8_t* jitSlabBase() const { return jit_slab_base_; }
  size_t jitSlabSize() const { return jit_slab_bytes_; }

  // Allocates page-aligned RW memory from the JIT slab (for JITLink memory manager).
  Result<void*> allocateJitPages(size_t size, size_t alignment = 4096);

  // Changes protection of a page-aligned range inside the arena (prot: PROT_READ, PROT_WRITE, PROT_EXEC).
  Error protectPages(void* addr, size_t size, int prot);

  // Releases pages back to the arena free list (madvise MADV_DONTNEED + PROT_NONE).
  Error freeJitPages(void* addr, size_t size);

  // Commits a sub-range inside the trampoline or dispatch region as RW (and later RX).
  Error commitRegion(void* addr, size_t size, int prot);

  size_t jitBytesUsed() const;

 private:
  struct FreeBlock {
    size_t offset;
    size_t size;
  };

  uint8_t* base_ = nullptr;
  size_t total_bytes_ = 0;

  uint8_t* trampoline_base_ = nullptr;
  size_t trampoline_bytes_ = 0;

  uint8_t* dispatch_base_ = nullptr;
  size_t dispatch_bytes_ = 0;

  uint8_t* jit_slab_base_ = nullptr;
  size_t jit_slab_bytes_ = 0;

  mutable std::mutex mu_;
  size_t jit_bump_offset_ = 0;
  std::vector<FreeBlock> free_list_;
};

}  // namespace llvmvm
