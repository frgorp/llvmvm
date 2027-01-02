#include "llvmvm/hotswap/trampoline_table.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace llvmvm::hotswap {

namespace {

static_assert(sizeof(std::atomic<void*>) == 8,
              "Dispatch slot must be an 8-byte atomic pointer");
static_assert(alignof(std::atomic<void*>) == 8,
              "Dispatch slot must be 8-byte aligned for atomic x86_64 RIP-relative loads");
static_assert(std::atomic<void*>::is_always_lock_free,
              "std::atomic<void*> must be lock-free on x86_64");

constexpr size_t kPageSize = 4096;
constexpr size_t kDispatchCommitChunk = 64 * 1024;  // 64 KiB = 8192 slots per commit

size_t roundDownPage(size_t n) { return n & ~(kPageSize - 1); }
size_t roundUpPage(size_t n) { return (n + kPageSize - 1) & ~(kPageSize - 1); }

int createNamedMemfd(const char* name) {
#if defined(SYS_memfd_create)
  return static_cast<int>(syscall(SYS_memfd_create, name, MFD_CLOEXEC));
#else
  (void)name;
  errno = ENOSYS;
  return -1;
#endif
}

}  // namespace

TrampolineTable::~TrampolineTable() {
  if (stub_rw_alias_ && stub_rw_alias_ != MAP_FAILED) {
    munmap(stub_rw_alias_, tramp_backing_size_);
    stub_rw_alias_ = nullptr;
  }
  if (lazy_rx_base_ && lazy_rx_base_ != MAP_FAILED) {
    munmap(lazy_rx_base_, lazy_backing_size_);
    lazy_rx_base_ = nullptr;
  }
  if (lazy_rw_alias_ && lazy_rw_alias_ != MAP_FAILED) {
    munmap(lazy_rw_alias_, lazy_backing_size_);
    lazy_rw_alias_ = nullptr;
  }
  if (fork_sentinel_) {
    munmap(fork_sentinel_, kPageSize);
    fork_sentinel_ = nullptr;
  }
  // Note: stub_base_ and dispatch_slots_ reside inside VMArena's VA range and
  // are unmapped by VMArena::~VMArena().
}

Error TrampolineTable::initialize(VMArena* arena) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!arena) {
    return Error::make(ErrorCode::InvalidArgument, "TrampolineTable::initialize: null VMArena");
  }
  if (!arena->trampolineBase() || !arena->dispatchBase() ||
      arena->trampolineSize() < kPageSize || arena->dispatchSize() < kPageSize) {
    return Error::make(ErrorCode::InvalidArgument,
                       "TrampolineTable::initialize: VMArena not initialized or regions too small");
  }

  arena_ = arena;
  stub_base_ = arena->trampolineBase();
  dispatch_slots_ = reinterpret_cast<std::atomic<void*>*>(arena->dispatchBase());

  const size_t max_by_stubs = roundDownPage(arena->trampolineSize()) / kStubStrideBytes;
  const size_t max_by_slots = roundDownPage(arena->dispatchSize()) / sizeof(std::atomic<void*>);
  // Cap below INT32_MAX so `push imm32(slot)` sign-extension always preserves exact SlotId.
  const size_t cap = std::min({max_by_stubs, max_by_slots,
                               static_cast<size_t>(std::numeric_limits<int32_t>::max())});
  if (cap == 0) {
    return Error::make(ErrorCode::InvalidArgument,
                       "TrampolineTable::initialize: invalid slot capacity");
  }
  max_slots_ = static_cast<uint32_t>(cap);
  tramp_backing_size_ = roundUpPage(static_cast<size_t>(max_slots_) * kStubStrideBytes);
  if (tramp_backing_size_ > arena->trampolineSize()) {
    tramp_backing_size_ = roundDownPage(arena->trampolineSize());
    max_slots_ = static_cast<uint32_t>(tramp_backing_size_ / kStubStrideBytes);
  }

  // Verify all RIP-relative disp32 offsets between first/last stub and first/last slot fit in int32_t.
  auto checkDisp = [&](uint32_t idx) -> bool {
    const uintptr_t next_rip =
        reinterpret_cast<uintptr_t>(stub_base_ + static_cast<size_t>(idx) * kStubStrideBytes + 10);
    const uintptr_t slot_addr = reinterpret_cast<uintptr_t>(&dispatch_slots_[idx]);
    const int64_t diff = static_cast<int64_t>(slot_addr) - static_cast<int64_t>(next_rip);
    return diff >= std::numeric_limits<int32_t>::min() &&
           diff <= std::numeric_limits<int32_t>::max();
  };
  if (!checkDisp(0) || !checkDisp(max_slots_ - 1)) {
    return Error::make(ErrorCode::InternalError,
                       "TrampolineTable: dispatch table exceeds +-2 GiB RIP-relative reach");
  }

  next_slot_.store(0, std::memory_order_relaxed);
  committed_stub_bytes_ = 0;
  committed_slot_bytes_ = 0;
  committed_lazy_bytes_ = 0;
  prewritten_slots_ = 0;
  fork_copies_ = 0;
  name_to_slot_.clear();
  creator_pid_ = static_cast<int32_t>(getpid());
  lazy_creator_pid_ = creator_pid_;

#if defined(MADV_WIPEONFORK)
  if (!fork_sentinel_) {
    void* sentinel = mmap(nullptr, kPageSize, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sentinel != MAP_FAILED) {
      if (madvise(sentinel, kPageSize, MADV_WIPEONFORK) == 0) {
        fork_sentinel_ = static_cast<uint32_t*>(sentinel);
      } else {
        munmap(sentinel, kPageSize);
      }
    }
  }
  if (fork_sentinel_) {
    fork_sentinel_[0] = 1;
    fork_sentinel_[1] = 1;
  }
#endif

  // 1. Dual-map canonical trampolines via memfd:
  //    stub_base_     -> permanent PROT_READ | PROT_EXEC (MAP_SHARED | MAP_FIXED)
  //    stub_rw_alias_ -> permanent PROT_READ | PROT_WRITE (MAP_SHARED)
  //    Zero mprotect calls on live RX pages!
  int fd = createNamedMemfd("llvmvm_trampolines");
  if (fd >= 0) {
    if (ftruncate(fd, static_cast<off_t>(tramp_backing_size_)) == 0) {
      void* rw = mmap(nullptr, tramp_backing_size_, PROT_READ | PROT_WRITE,
                      MAP_SHARED, fd, 0);
      if (rw != MAP_FAILED) {
        void* rx = mmap(stub_base_, tramp_backing_size_, PROT_READ | PROT_EXEC,
                        MAP_SHARED | MAP_FIXED, fd, 0);
        if (rx == stub_base_) {
          stub_rw_alias_ = static_cast<uint8_t*>(rw);
        } else {
          munmap(rw, tramp_backing_size_);
        }
      }
    }
    // The mappings keep the backing object alive. A forked worker can replace this
    // descriptor number with guest IPC before it first emits a private trampoline.
    close(fd);
  }

  // 2. Dual-map per-slot lazy-entry stub pool via sparse memfd (0 physical RAM until used!):
  //    [0..7]                  : atomic void* lazy_resolver_entry_ (asm entry target)
  //    [8..15]                 : 0xCC padding
  //    [16 + slot*16 .. +15]   : endbr64; push imm32(slot); jmp qword ptr [rip + disp32(base+0)]; int3
  //    Every lazy stub sits within +-64 MiB of base+0 (strictly within +-2 GiB!) and never
  //    reduces VMArena's trampoline or JIT slab capacity.
  lazy_backing_size_ =
      roundUpPage(kLazyHeaderBytes + static_cast<size_t>(max_slots_) * kLazyStubStrideBytes);
  int lfd = createNamedMemfd("llvmvm_lazy_stubs");
  if (lfd >= 0) {
    if (ftruncate(lfd, static_cast<off_t>(lazy_backing_size_)) == 0) {
      void* lrw = mmap(nullptr, lazy_backing_size_, PROT_READ | PROT_WRITE,
                       MAP_SHARED, lfd, 0);
      if (lrw != MAP_FAILED) {
        void* lrx = mmap(nullptr, lazy_backing_size_, PROT_READ | PROT_EXEC,
                         MAP_SHARED, lfd, 0);
        if (lrx != MAP_FAILED) {
          lazy_rw_alias_ = static_cast<uint8_t*>(lrw);
          lazy_rx_base_ = static_cast<uint8_t*>(lrx);
          void* cur_entry = lazy_resolver_entry_.load(std::memory_order_acquire);
          std::memset(lazy_rw_alias_, 0xCC, kLazyHeaderBytes);
          __atomic_store_n(reinterpret_cast<void**>(lazy_rw_alias_), cur_entry, __ATOMIC_RELEASE);
          committed_lazy_bytes_ = kLazyHeaderBytes;
        } else {
          munmap(lrw, lazy_backing_size_);
        }
      }
    }
    close(lfd);
  }

  return Error::success();
}

bool TrampolineTable::sharesInheritedStubsLocked() const {
  if (fork_sentinel_) return fork_sentinel_[0] != 1 || fork_sentinel_[1] != 1;
  const int32_t pid = static_cast<int32_t>(getpid());
  return pid != creator_pid_ || pid != lazy_creator_pid_;
}

Error TrampolineTable::ensureForkPrivateDualMapLocked() {
  if (!stub_rw_alias_) {
    return Error::success();
  }
  if (fork_sentinel_ && fork_sentinel_[0] == 1) {
    return Error::success();
  }
  const int32_t cur_pid = static_cast<int32_t>(getpid());
  if (!fork_sentinel_ && cur_pid == creator_pid_) {
    return Error::success();
  }

  // Forked child process (e.g. Chrome Zygote child): clone a private memfd copy so new
  // stub allocations in this child never race sibling processes on MAP_SHARED pages.
  int new_fd = createNamedMemfd("llvmvm_trampolines");
  if (new_fd < 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("memfd_create after fork failed: ") + std::strerror(errno));
  }
  if (ftruncate(new_fd, static_cast<off_t>(tramp_backing_size_)) != 0) {
    int err = errno;
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("ftruncate after fork failed: ") + std::strerror(err));
  }
  void* new_rw = mmap(nullptr, tramp_backing_size_, PROT_READ | PROT_WRITE,
                      MAP_SHARED, new_fd, 0);
  if (new_rw == MAP_FAILED) {
    int err = errno;
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("mmap RW alias after fork failed: ") + std::strerror(err));
  }
  if (committed_stub_bytes_ > 0) {
    std::memcpy(new_rw, stub_rw_alias_, committed_stub_bytes_);
  }
  void* new_rx = mmap(stub_base_, tramp_backing_size_, PROT_READ | PROT_EXEC,
                      MAP_SHARED | MAP_FIXED, new_fd, 0);
  if (new_rx != stub_base_) {
    int err = errno;
    munmap(new_rw, tramp_backing_size_);
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("mmap RX replacement after fork failed: ") + std::strerror(err));
  }

  munmap(stub_rw_alias_, tramp_backing_size_);
  close(new_fd);
  stub_rw_alias_ = static_cast<uint8_t*>(new_rw);
  creator_pid_ = cur_pid;
  ++fork_copies_;
  if (fork_sentinel_) fork_sentinel_[0] = 1;
  return Error::success();
}

Error TrampolineTable::ensureLazyForkPrivateDualMapLocked() {
  if (!lazy_rw_alias_ || !lazy_rx_base_) {
    return Error::success();
  }
  if (fork_sentinel_ && fork_sentinel_[1] == 1) {
    return Error::success();
  }
  const int32_t cur_pid = static_cast<int32_t>(getpid());
  if (!fork_sentinel_ && cur_pid == lazy_creator_pid_) {
    return Error::success();
  }

  int new_fd = createNamedMemfd("llvmvm_lazy_stubs");
  if (new_fd < 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("lazy memfd_create after fork failed: ") + std::strerror(errno));
  }
  if (ftruncate(new_fd, static_cast<off_t>(lazy_backing_size_)) != 0) {
    int err = errno;
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("lazy ftruncate after fork failed: ") + std::strerror(err));
  }
  void* new_rw = mmap(nullptr, lazy_backing_size_, PROT_READ | PROT_WRITE,
                      MAP_SHARED, new_fd, 0);
  if (new_rw == MAP_FAILED) {
    int err = errno;
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("lazy mmap RW after fork failed: ") + std::strerror(err));
  }
  if (committed_lazy_bytes_ > 0) {
    std::memcpy(new_rw, lazy_rw_alias_, committed_lazy_bytes_);
  }
  void* new_rx = mmap(lazy_rx_base_, lazy_backing_size_, PROT_READ | PROT_EXEC,
                      MAP_SHARED | MAP_FIXED, new_fd, 0);
  if (new_rx != lazy_rx_base_) {
    int err = errno;
    munmap(new_rw, lazy_backing_size_);
    close(new_fd);
    return Error::make(ErrorCode::IOError,
                       std::string("lazy mmap RX after fork failed: ") + std::strerror(err));
  }

  munmap(lazy_rw_alias_, lazy_backing_size_);
  close(new_fd);
  lazy_rw_alias_ = static_cast<uint8_t*>(new_rw);
  lazy_creator_pid_ = cur_pid;
  ++fork_copies_;
  if (fork_sentinel_) fork_sentinel_[1] = 1;
  return Error::success();
}

Error TrampolineTable::commitDispatchSlotsLocked(uint32_t needed_slots) {
  const size_t needed_bytes = static_cast<size_t>(needed_slots) * sizeof(std::atomic<void*>);
  if (needed_bytes <= committed_slot_bytes_) {
    return Error::success();
  }
  const size_t max_bytes = static_cast<size_t>(max_slots_) * sizeof(std::atomic<void*>);
  size_t target_bytes = committed_slot_bytes_;
  while (target_bytes < needed_bytes) {
    target_bytes += kDispatchCommitChunk;
  }
  target_bytes = std::min(roundUpPage(target_bytes), roundUpPage(max_bytes));
  if (target_bytes > arena_->dispatchSize()) {
    target_bytes = roundDownPage(arena_->dispatchSize());
  }
  if (target_bytes < needed_bytes) {
    return Error::make(ErrorCode::InternalError, "TrampolineTable: dispatch table exhausted");
  }

  uint8_t* region = reinterpret_cast<uint8_t*>(dispatch_slots_) + committed_slot_bytes_;
  const size_t delta = target_bytes - committed_slot_bytes_;
  if (auto err = arena_->commitRegion(region, delta, PROT_READ | PROT_WRITE); err) {
    return err;
  }

  const size_t first_slot = committed_slot_bytes_ / sizeof(std::atomic<void*>);
  const size_t last_slot = target_bytes / sizeof(std::atomic<void*>);
  for (size_t i = first_slot; i < last_slot; ++i) {
    new (&dispatch_slots_[i]) std::atomic<void*>(nullptr);
  }
  committed_slot_bytes_ = target_bytes;
  return Error::success();
}

void TrampolineTable::writeStubBytes(uint8_t* dst, SlotId slot) const {
  const uintptr_t stub_addr =
      reinterpret_cast<uintptr_t>(stub_base_ + static_cast<size_t>(slot) * kStubStrideBytes);
  const uintptr_t next_rip = stub_addr + 10;  // 4B endbr64 + 6B jmp [rip+disp32]
  const uintptr_t slot_addr = reinterpret_cast<uintptr_t>(&dispatch_slots_[slot]);
  const int32_t disp32 =
      static_cast<int32_t>(static_cast<int64_t>(slot_addr) - static_cast<int64_t>(next_rip));

  uint8_t code[kStubStrideBytes] = {
      0xF3, 0x0F, 0x1E, 0xFA,  // endbr64
      0xFF, 0x25,              // jmp qword ptr [rip + disp32]
      0x00, 0x00, 0x00, 0x00,  // disp32 (filled below)
      0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,  // int3 padding
  };
  std::memcpy(code + 6, &disp32, sizeof(disp32));
  std::memcpy(dst, code, kStubStrideBytes);
}

void TrampolineTable::writeLazyStubBytes(uint8_t* dst, SlotId slot) const {
  // Layout at lazy_rx_base_ + kLazyHeaderBytes + slot * 16:
  //   [0..3]  F3 0F 1E FA            endbr64 (CET/IBT safe indirect target from StubAddr)
  //   [4..8]  68 <imm32(slot)>       push imm32(slot)  (aligns RSP % 16 == 0, pushes slot_id)
  //   [9..14] FF 25 <disp32>         jmp qword ptr [rip + disp32] -> *(lazy_rx_base_ + 0)
  //   [15]    CC                     int3 padding
  const size_t stub_off = kLazyHeaderBytes + static_cast<size_t>(slot) * kLazyStubStrideBytes;
  const int64_t next_rip_off = static_cast<int64_t>(stub_off + 15);
  const int32_t disp32 = static_cast<int32_t>(0LL - next_rip_off);

  uint8_t code[kLazyStubStrideBytes] = {
      0xF3, 0x0F, 0x1E, 0xFA,  // endbr64
      0x68,                    // push imm32
      0x00, 0x00, 0x00, 0x00,  // imm32(slot)
      0xFF, 0x25,              // jmp qword ptr [rip + disp32]
      0x00, 0x00, 0x00, 0x00,  // disp32 -> lazy_rx_base_ + 0
      0xCC,                    // int3
  };
  std::memcpy(code + 5, &slot, sizeof(slot));
  std::memcpy(code + 11, &disp32, sizeof(disp32));
  std::memcpy(dst, code, kLazyStubStrideBytes);
}

Error TrampolineTable::emitStubLocked(SlotId slot) {
  const size_t offset = static_cast<size_t>(slot) * kStubStrideBytes;
  const size_t end_offset = offset + kStubStrideBytes;

  if (slot < prewritten_slots_) return Error::success();
  if (stub_rw_alias_) {
    if (auto err = ensureForkPrivateDualMapLocked(); err) {
      return err;
    }
    writeStubBytes(stub_rw_alias_ + offset, slot);
    std::atomic_thread_fence(std::memory_order_release);
    if (end_offset > committed_stub_bytes_) {
      committed_stub_bytes_ = end_offset;
    }
    return Error::success();
  }

  // Fallback path (no memfd): pre-populate an entire 4 KiB page of deterministic stubs
  // while uncommitted/RW, then flip that brand-new page to RX permanently.
  if (end_offset <= committed_stub_bytes_) {
    return Error::success();
  }
  const size_t new_committed = roundUpPage(end_offset);
  if (new_committed > tramp_backing_size_) {
    return Error::make(ErrorCode::InternalError, "TrampolineTable: stub arena exhausted");
  }
  uint8_t* page_start = stub_base_ + committed_stub_bytes_;
  const size_t delta = new_committed - committed_stub_bytes_;
  if (auto err = arena_->commitRegion(page_start, delta, PROT_READ | PROT_WRITE); err) {
    return err;
  }
  const SlotId first_slot = static_cast<SlotId>(committed_stub_bytes_ / kStubStrideBytes);
  const SlotId last_slot = static_cast<SlotId>(new_committed / kStubStrideBytes);
  for (SlotId s = first_slot; s < last_slot; ++s) {
    writeStubBytes(stub_base_ + static_cast<size_t>(s) * kStubStrideBytes, s);
  }
  std::atomic_thread_fence(std::memory_order_release);
  if (auto err = arena_->protectPages(page_start, delta, PROT_READ | PROT_EXEC); err) {
    return err;
  }
  committed_stub_bytes_ = new_committed;
  return Error::success();
}

Result<SlotId> TrampolineTable::getOrCreateSlot(std::string_view canonical_name,
                                                void* initial_target) {
  if (canonical_name.empty()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "TrampolineTable::getOrCreateSlot: empty symbol name");
  }
  std::lock_guard<std::mutex> lock(mu_);
  if (!arena_ || !stub_base_ || !dispatch_slots_) {
    return Error::make(ErrorCode::InternalError, "TrampolineTable not initialized");
  }

  auto it = name_to_slot_.find(canonical_name);
  if (it != name_to_slot_.end()) {
    const SlotId existing = it->second;
    if (initial_target != nullptr) {
      // Fill in target only if slot is currently nullptr or a lazy stub (when upgrading to real target).
      void* cur = dispatch_slots_[existing].load(std::memory_order_acquire);
      if (cur == nullptr || (!isLazyStub(initial_target) && isLazyStub(cur))) {
        dispatch_slots_[existing].compare_exchange_strong(
            cur, initial_target, std::memory_order_release, std::memory_order_relaxed);
      }
    }
    return existing;
  }

  const SlotId slot = next_slot_.load(std::memory_order_relaxed);
  if (slot >= max_slots_) {
    return Error::make(ErrorCode::InternalError, "TrampolineTable capacity exceeded");
  }

  if (auto err = commitDispatchSlotsLocked(slot + 1); err) {
    return err;
  }

  // Publish target before emitting stub and exposing SlotId.
  dispatch_slots_[slot].store(initial_target, std::memory_order_release);

  if (auto err = emitStubLocked(slot); err) {
    return err;
  }

  next_slot_.store(slot + 1, std::memory_order_release);
  name_to_slot_.emplace(std::string(canonical_name), slot);
  return slot;
}

void TrampolineTable::setLazyResolverEntry(void* asm_entry) {
  std::lock_guard<std::mutex> lock(mu_);
  lazy_resolver_entry_.store(asm_entry, std::memory_order_release);
  if (lazy_rw_alias_) {
    (void)ensureLazyForkPrivateDualMapLocked();
    __atomic_store_n(reinterpret_cast<void**>(lazy_rw_alias_), asm_entry, __ATOMIC_RELEASE);
  }
}

void* TrampolineTable::getOrCreateLazyStub(SlotId slot) {
  std::lock_guard<std::mutex> lock(mu_);
  if (!lazy_rx_base_ || !lazy_rw_alias_ || !dispatch_slots_ ||
      slot >= next_slot_.load(std::memory_order_acquire)) {
    return nullptr;
  }

  const size_t offset = kLazyHeaderBytes + static_cast<size_t>(slot) * kLazyStubStrideBytes;
  const size_t end_offset = offset + kLazyStubStrideBytes;
  if (end_offset > lazy_backing_size_) {
    return nullptr;
  }

  // Emit deterministic 16-byte lazy stub if not yet written for this slot.
  if (slot >= prewritten_slots_) {
    if (auto err = ensureLazyForkPrivateDualMapLocked(); err) {
      return nullptr;
    }
    if (lazy_rw_alias_[offset] != 0xF3) {
      writeLazyStubBytes(lazy_rw_alias_ + offset, slot);
      std::atomic_thread_fence(std::memory_order_release);
      if (end_offset > committed_lazy_bytes_) {
        committed_lazy_bytes_ = end_offset;
      }
    }
  }

  void* lazy_stub_addr = lazy_rx_base_ + offset;
  // Install lazy stub as initial dispatch target ONLY if slot is still unbound (nullptr).
  void* expected = nullptr;
  dispatch_slots_[slot].compare_exchange_strong(
      expected, lazy_stub_addr, std::memory_order_release, std::memory_order_relaxed);
  return lazy_stub_addr;
}

void TrampolineTable::reserveSpareStubs(uint32_t count) {
  std::lock_guard<std::mutex> lock(mu_);
  // Writing into inherited memfds would race the parent and siblings.
  if (!stub_rw_alias_ || !lazy_rw_alias_ || sharesInheritedStubsLocked()) return;
  const uint32_t used = next_slot_.load(std::memory_order_relaxed);
  const uint32_t lazy_capacity = static_cast<uint32_t>(
      (lazy_backing_size_ - kLazyHeaderBytes) / kLazyStubStrideBytes);
  const uint32_t end = used + std::min(count, std::min(max_slots_, lazy_capacity) - used);
  for (SlotId slot = prewritten_slots_; slot < end; ++slot) {
    // Canonical stubs of used slots exist already, lazy ones only for slots that needed one.
    if (slot >= used) {
      writeStubBytes(stub_rw_alias_ + static_cast<size_t>(slot) * kStubStrideBytes, slot);
    }
    uint8_t* lazy =
        lazy_rw_alias_ + kLazyHeaderBytes + static_cast<size_t>(slot) * kLazyStubStrideBytes;
    if (*lazy != 0xF3) writeLazyStubBytes(lazy, slot);
  }
  if (end <= prewritten_slots_) return;
  std::atomic_thread_fence(std::memory_order_release);
  prewritten_slots_ = end;
  committed_stub_bytes_ =
      std::max(committed_stub_bytes_, static_cast<size_t>(end) * kStubStrideBytes);
  committed_lazy_bytes_ =
      std::max(committed_lazy_bytes_,
               kLazyHeaderBytes + static_cast<size_t>(end) * kLazyStubStrideBytes);
}

uint32_t TrampolineTable::spareStubCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  const uint32_t used = next_slot_.load(std::memory_order_relaxed);
  return prewritten_slots_ > used ? prewritten_slots_ - used : 0;
}

uint32_t TrampolineTable::forkCopyCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return fork_copies_;
}

bool TrampolineTable::isLazyStub(void* target) const {
  if (!lazy_rx_base_ || !target) return false;
  const uintptr_t p = reinterpret_cast<uintptr_t>(target);
  const uintptr_t base = reinterpret_cast<uintptr_t>(lazy_rx_base_) + kLazyHeaderBytes;
  const uintptr_t end = reinterpret_cast<uintptr_t>(lazy_rx_base_) + lazy_backing_size_;
  return p >= base && p < end;
}

std::optional<SlotId> TrampolineTable::lookupSlot(std::string_view canonical_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = name_to_slot_.find(canonical_name);
  if (it == name_to_slot_.end()) return std::nullopt;
  return it->second;
}

void* TrampolineTable::getStubAddr(SlotId slot) const {
  if (!stub_base_ || slot >= next_slot_.load(std::memory_order_acquire)) {
    return nullptr;
  }
  return stub_base_ + static_cast<size_t>(slot) * kStubStrideBytes;
}

void TrampolineTable::setTarget(SlotId slot, void* new_target) {
  if (!dispatch_slots_ || slot >= next_slot_.load(std::memory_order_acquire)) {
    return;
  }
  dispatch_slots_[slot].store(new_target, std::memory_order_release);
}

void* TrampolineTable::getTarget(SlotId slot) const {
  if (!dispatch_slots_ || slot >= next_slot_.load(std::memory_order_acquire)) {
    return nullptr;
  }
  return dispatch_slots_[slot].load(std::memory_order_acquire);
}

bool TrampolineTable::casTarget(SlotId slot, void* expected, void* desired) {
  if (!dispatch_slots_ || slot >= next_slot_.load(std::memory_order_acquire)) {
    return false;
  }
  return dispatch_slots_[slot].compare_exchange_strong(
      expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
}

std::atomic<void*>* TrampolineTable::getSlotPtr(SlotId slot) const {
  if (!dispatch_slots_ || slot >= next_slot_.load(std::memory_order_acquire)) {
    return nullptr;
  }
  return &dispatch_slots_[slot];
}

uint32_t TrampolineTable::slotCount() const {
  return next_slot_.load(std::memory_order_acquire);
}

}  // namespace llvmvm::hotswap
