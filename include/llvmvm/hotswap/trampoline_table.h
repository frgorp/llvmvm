#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "llvmvm/core/arena.h"
#include "llvmvm/core/types.h"

namespace llvmvm::hotswap {

// Allocates immutable 16-byte x86_64 RIP-relative indirect trampolines in VMArena's
// RX Trampoline region paired with 8-byte atomic RW slots in VMArena's Dispatch Table:
//   endbr64                              ; 4 bytes (F3 0F 1E FA)
//   jmp qword ptr [rip + disp32]         ; 6 bytes (FF 25 disp32) -> loads dispatch_slots_[slot]
//   int3 x 6                             ; 6 bytes padding (16-byte aligned)
//
// Invariant: Every hotswappable function's canonical address is StubAddr(slot),
// immutable for the lifetime of the process. Swapping a function is a single
// release-store to dispatch_slots_[slot] with zero code patching or mprotect.
class TrampolineTable {
 public:
  static constexpr size_t kStubStrideBytes = 16;

  TrampolineTable() = default;
  ~TrampolineTable();

  TrampolineTable(const TrampolineTable&) = delete;
  TrampolineTable& operator=(const TrampolineTable&) = delete;

  Error initialize(VMArena* arena);

  // Gets an existing slot for `canonical_name` or allocates a new one pointing to `initial_target`.
  Result<SlotId> getOrCreateSlot(std::string_view canonical_name,
                                 void* initial_target = nullptr);

  std::optional<SlotId> lookupSlot(std::string_view canonical_name) const;

  // Returns the immutable executable trampoline address for `slot`.
  void* getStubAddr(SlotId slot) const;

  // Lock-free atomic dispatch slot update (the live hotswap commit operation).
  void setTarget(SlotId slot, void* new_target);
  void* getTarget(SlotId slot) const;
  bool casTarget(SlotId slot, void* expected, void* desired);
  void updateSlot(SlotId slot, void* new_target) { setTarget(slot, new_target); }
  void* readSlot(SlotId slot) const { return getTarget(slot); }

  // True lazy-on-first-call stub support (reusing a dedicated memfd dual-mapped RX/RW pool):
  // - `setLazyResolverEntry`: registers the x86_64 SysV ABI asm entry (`__llvmvm_lazy_resolve_asm`)
  //   that receives `slot_id` at `[rsp+0]` (`rsp % 16 == 0`) and caller `ret_addr` at `[rsp+8]`.
  // - `getOrCreateLazyStub`: emits a 16-byte RX lazy stub (`endbr64; push imm32(slot); jmp [rip+disp32]`)
  //   and CAS-installs it into `dispatch_slots_[slot]` if currently `nullptr`.
  // - `isLazyStub`: lock-free O(1) check whether `target` points into the lazy-stub pool.
  void setLazyResolverEntry(void* asm_entry);
  void* getOrCreateLazyStub(SlotId slot);
  bool isLazyStub(void* target) const;

  // Writes the stubs and lazy stubs of the next `count` unused slots ahead of time (stub bytes
  // depend only on the slot number). A forked child that stays within these slots keeps using
  // the inherited mappings instead of copying them. No-op in a child still sharing them, or
  // without dual mappings.
  void reserveSpareStubs(uint32_t count);
  // Spare stubs left for forked children. 0 if reserveSpareStubs() was never called.
  uint32_t spareStubCount() const;
  // How often this process replaced inherited stub mappings with private copies.
  uint32_t forkCopyCount() const;

  // Returns pointer to the underlying atomic slot (useful for diagnostics/fast inspection).
  std::atomic<void*>* getSlotPtr(SlotId slot) const;

  uint32_t slotCount() const;
  uint32_t capacity() const { return max_slots_; }
  bool usingDualMapping() const { return stub_rw_alias_ != nullptr; }

 private:
  static constexpr size_t kLazyHeaderBytes = 16;  // [0..7] = asm_entry pointer, [8..15] = pad
  static constexpr size_t kLazyStubStrideBytes = 16;

  struct TransparentHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };
  struct TransparentEq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
      return a == b;
    }
  };

  // True while this process still shares the stub memfds with its parent.
  bool sharesInheritedStubsLocked() const;
  Error ensureForkPrivateDualMapLocked();
  Error ensureLazyForkPrivateDualMapLocked();
  Error commitDispatchSlotsLocked(uint32_t needed_slots);
  Error emitStubLocked(SlotId slot);
  void writeStubBytes(uint8_t* dst, SlotId slot) const;
  void writeLazyStubBytes(uint8_t* dst, SlotId slot) const;

  VMArena* arena_ = nullptr;
  uint8_t* stub_base_ = nullptr;
  std::atomic<void*>* dispatch_slots_ = nullptr;
  uint32_t max_slots_ = 0;

  // memfd dual-mapping for canonical trampolines: stub_base_ (RX) + stub_rw_alias_ (RW).
  uint8_t* stub_rw_alias_ = nullptr;
  size_t tramp_backing_size_ = 0;
  int32_t creator_pid_ = 0;

  // memfd dual-mapping for per-slot lazy-entry stubs: lazy_rx_base_ (RX) + lazy_rw_alias_ (RW).
  uint8_t* lazy_rx_base_ = nullptr;
  uint8_t* lazy_rw_alias_ = nullptr;
  size_t lazy_backing_size_ = 0;
  size_t committed_lazy_bytes_ = 0;
  int32_t lazy_creator_pid_ = 0;
  // Single anonymous MADV_WIPEONFORK page (index 0 = tramp, index 1 = lazy). The kernel
  // atomically zeroes it across both fork() and raw clone(), avoiding per-stub getpid().
  uint32_t* fork_sentinel_ = nullptr;
  std::atomic<void*> lazy_resolver_entry_{nullptr};

  mutable std::mutex mu_;
  std::atomic<uint32_t> next_slot_{0};
  size_t committed_stub_bytes_ = 0;
  size_t committed_slot_bytes_ = 0;
  // Slots below this have both stubs written, and had them before any later fork().
  uint32_t prewritten_slots_ = 0;
  uint32_t fork_copies_ = 0;
  std::unordered_map<std::string, SlotId, TransparentHash, TransparentEq> name_to_slot_;
};

}  // namespace llvmvm::hotswap
