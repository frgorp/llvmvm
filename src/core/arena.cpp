#include "llvmvm/core/arena.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

namespace llvmvm {

namespace {

size_t systemPageSize() {
  static const size_t ps = []() -> size_t {
    long v = sysconf(_SC_PAGESIZE);
    return (v > 0) ? static_cast<size_t>(v) : 4096ULL;
  }();
  return ps;
}

inline bool isPowerOfTwo(size_t v) {
  return v != 0 && (v & (v - 1)) == 0;
}

inline size_t alignUp(size_t val, size_t align) {
  return (val + align - 1) & ~(align - 1);
}

inline size_t alignDown(size_t val, size_t align) {
  return val & ~(align - 1);
}

}  // namespace

VMArena::~VMArena() {
  if (base_ != nullptr && total_bytes_ > 0) {
    ::munmap(base_, total_bytes_);
    base_ = nullptr;
    total_bytes_ = 0;
    trampoline_base_ = nullptr;
    trampoline_bytes_ = 0;
    dispatch_base_ = nullptr;
    dispatch_bytes_ = 0;
    jit_slab_base_ = nullptr;
    jit_slab_bytes_ = 0;
  }
}

Error VMArena::initialize(size_t total_bytes,
                          size_t trampoline_bytes,
                          size_t dispatch_bytes) {
  std::lock_guard<std::mutex> lock(mu_);
  if (base_ != nullptr) {
    return Error::make(ErrorCode::InvalidArgument, "VMArena is already initialized");
  }

  const size_t ps = systemPageSize();
  const size_t aligned_tramp = alignUp(trampoline_bytes, ps);
  const size_t aligned_disp = alignUp(dispatch_bytes, ps);
  const size_t aligned_total = alignUp(total_bytes, ps);

  if (aligned_total == 0 || aligned_tramp + aligned_disp >= aligned_total) {
    return Error::make(
        ErrorCode::InvalidArgument,
        "VMArena sizes invalid: total_bytes must exceed trampoline_bytes + dispatch_bytes");
  }

  // Reserve contiguous PROT_NONE VA space with zero upfront physical page allocation, then trim it
  // to a huge page boundary.
  auto* mem = static_cast<uint8_t*>(::mmap(nullptr, aligned_total + kHugePageSize, PROT_NONE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
  if (mem == MAP_FAILED) {
    return Error::make(ErrorCode::IOError,
                       std::string("VMArena mmap reservation failed: ") + std::strerror(errno));
  }
  const size_t lead = alignUp(reinterpret_cast<uintptr_t>(mem), kHugePageSize) -
                      reinterpret_cast<uintptr_t>(mem);
  if (lead > 0) ::munmap(mem, lead);
  ::munmap(mem + lead + aligned_total, kHugePageSize - lead);

  base_ = mem + lead;
  total_bytes_ = aligned_total;

  trampoline_base_ = base_;
  trampoline_bytes_ = aligned_tramp;

  dispatch_base_ = trampoline_base_ + trampoline_bytes_;
  dispatch_bytes_ = aligned_disp;

  jit_slab_base_ = dispatch_base_ + dispatch_bytes_;
  jit_slab_bytes_ = total_bytes_ - trampoline_bytes_ - dispatch_bytes_;

  jit_bump_offset_ = 0;
  free_list_.clear();
  return Error::success();
}

Result<void*> VMArena::allocateJitPages(size_t size, size_t alignment) {
  const size_t ps = systemPageSize();
  if (alignment == 0) alignment = ps;
  if (!isPowerOfTwo(alignment)) {
    return Error::make(ErrorCode::InvalidArgument,
                       "VMArena::allocateJitPages alignment must be a power of 2");
  }
  const size_t eff_align = std::max(alignment, ps);
  const size_t req_size = alignUp(size == 0 ? ps : size, ps);

  std::lock_guard<std::mutex> lock(mu_);
  if (base_ == nullptr) {
    return Error::make(ErrorCode::InternalError, "VMArena is not initialized");
  }

  // Best-fit search in free_list_ supporting arbitrary page-multiple alignment.
  size_t best_idx = free_list_.size();
  size_t best_waste = SIZE_MAX;
  size_t best_aligned_off = 0;

  for (size_t i = 0; i < free_list_.size(); ++i) {
    const FreeBlock& blk = free_list_[i];
    const uintptr_t blk_addr = reinterpret_cast<uintptr_t>(jit_slab_base_ + blk.offset);
    const uintptr_t aligned_addr = alignUp(blk_addr, eff_align);
    const size_t pad = static_cast<size_t>(aligned_addr - blk_addr);
    if (pad <= blk.size && blk.size - pad >= req_size) {
      const size_t waste = blk.size - req_size;
      if (waste < best_waste) {
        best_waste = waste;
        best_idx = i;
        best_aligned_off = blk.offset + pad;
        if (waste == 0) break;
      }
    }
  }

  size_t alloc_offset = 0;
  bool from_free_list = false;
  FreeBlock saved_blk{};

  if (best_idx < free_list_.size()) {
    from_free_list = true;
    saved_blk = free_list_[best_idx];
    alloc_offset = best_aligned_off;
    free_list_.erase(free_list_.begin() + static_cast<std::ptrdiff_t>(best_idx));

    const size_t leading = alloc_offset - saved_blk.offset;
    const size_t trailing = (saved_blk.offset + saved_blk.size) - (alloc_offset + req_size);
    if (leading > 0) {
      free_list_.push_back({saved_blk.offset, leading});
    }
    if (trailing > 0) {
      free_list_.push_back({alloc_offset + req_size, trailing});
    }
    std::sort(free_list_.begin(), free_list_.end(),
              [](const FreeBlock& a, const FreeBlock& b) { return a.offset < b.offset; });
  } else {
    const uintptr_t cur_addr = reinterpret_cast<uintptr_t>(jit_slab_base_ + jit_bump_offset_);
    const uintptr_t aligned_addr = alignUp(cur_addr, eff_align);
    const size_t pad = static_cast<size_t>(aligned_addr - cur_addr);
    if (pad > jit_slab_bytes_ - jit_bump_offset_ ||
        req_size > jit_slab_bytes_ - jit_bump_offset_ - pad) {
      return Error::make(ErrorCode::IOError,
                         "VMArena JIT slab exhausted (requested " + std::to_string(req_size) +
                             " bytes, used " + std::to_string(jit_bump_offset_) + " / " +
                             std::to_string(jit_slab_bytes_) + ")");
    }
    alloc_offset = jit_bump_offset_ + pad;
    if (pad > 0) {
      free_list_.push_back({jit_bump_offset_, pad});
    }
    jit_bump_offset_ = alloc_offset + req_size;
  }

  void* ptr = jit_slab_base_ + alloc_offset;
  if (::mprotect(ptr, req_size, PROT_READ | PROT_WRITE) != 0) {
    int err = errno;
    // Roll back allocation metadata on mprotect failure.
    if (!from_free_list && jit_bump_offset_ == alloc_offset + req_size) {
      jit_bump_offset_ = alloc_offset;
    } else {
      free_list_.push_back({alloc_offset, req_size});
      std::sort(free_list_.begin(), free_list_.end(),
                [](const FreeBlock& a, const FreeBlock& b) { return a.offset < b.offset; });
    }
    return Error::make(ErrorCode::IOError,
                       std::string("VMArena::allocateJitPages mprotect(RW) failed: ") +
                           std::strerror(err));
  }

  return ptr;
}

Error VMArena::protectPages(void* addr, size_t size, int prot) {
  if (base_ == nullptr) {
    return Error::make(ErrorCode::InternalError, "VMArena is not initialized");
  }
  if (size == 0) return Error::success();

  const size_t ps = systemPageSize();
  const uintptr_t base_u = reinterpret_cast<uintptr_t>(base_);
  const uintptr_t end_u = base_u + total_bytes_;
  const uintptr_t req_start = reinterpret_cast<uintptr_t>(addr);
  const uintptr_t aligned_start = alignDown(req_start, ps);
  const uintptr_t aligned_end = alignUp(req_start + size, ps);

  if (aligned_start < base_u || aligned_end > end_u || aligned_end < aligned_start) {
    return Error::make(ErrorCode::InvalidArgument,
                       "VMArena::protectPages range is outside the arena");
  }

  if (::mprotect(reinterpret_cast<void*>(aligned_start),
                 static_cast<size_t>(aligned_end - aligned_start),
                 prot) != 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("VMArena::protectPages mprotect failed: ") +
                           std::strerror(errno));
  }
  return Error::success();
}

Error VMArena::freeJitPages(void* addr, size_t size) {
  if (base_ == nullptr) {
    return Error::make(ErrorCode::InternalError, "VMArena is not initialized");
  }
  if (addr == nullptr || size == 0) return Error::success();

  const size_t ps = systemPageSize();
  const uintptr_t slab_start = reinterpret_cast<uintptr_t>(jit_slab_base_);
  const uintptr_t slab_end = slab_start + jit_slab_bytes_;
  const uintptr_t req_start = reinterpret_cast<uintptr_t>(addr);
  const size_t req_size = alignUp(size, ps);

  if ((req_start & (ps - 1)) != 0 || req_start < slab_start ||
      req_size > slab_end - req_start) {
    return Error::make(ErrorCode::InvalidArgument,
                       "VMArena::freeJitPages range must be page-aligned and within JIT slab");
  }

  // Return physical pages to the OS and guard the VA range.
  (void)::madvise(addr, req_size, MADV_DONTNEED);
  if (::mprotect(addr, req_size, PROT_NONE) != 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("VMArena::freeJitPages mprotect(PROT_NONE) failed: ") +
                           std::strerror(errno));
  }

  const size_t offset = static_cast<size_t>(req_start - slab_start);
  std::lock_guard<std::mutex> lock(mu_);

  free_list_.push_back({offset, req_size});
  std::sort(free_list_.begin(), free_list_.end(),
            [](const FreeBlock& a, const FreeBlock& b) { return a.offset < b.offset; });

  // Coalesce adjacent free blocks.
  std::vector<FreeBlock> merged;
  merged.reserve(free_list_.size());
  for (const auto& blk : free_list_) {
    if (!merged.empty() && merged.back().offset + merged.back().size == blk.offset) {
      merged.back().size += blk.size;
    } else {
      merged.push_back(blk);
    }
  }

  // Reclaim trailing free space back into bump pointer.
  while (!merged.empty() && merged.back().offset + merged.back().size == jit_bump_offset_) {
    jit_bump_offset_ = merged.back().offset;
    merged.pop_back();
  }

  free_list_ = std::move(merged);
  return Error::success();
}

Error VMArena::commitRegion(void* addr, size_t size, int prot) {
  return protectPages(addr, size, prot);
}

size_t VMArena::jitBytesUsed() const {
  std::lock_guard<std::mutex> lock(mu_);
  size_t free_bytes = 0;
  for (const auto& blk : free_list_) {
    free_bytes += blk.size;
  }
  return jit_bump_offset_ >= free_bytes ? (jit_bump_offset_ - free_bytes) : 0;
}

}  // namespace llvmvm
