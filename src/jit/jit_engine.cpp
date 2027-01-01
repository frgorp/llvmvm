#include "llvmvm/jit/jit_engine.h"

#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/JITLink/x86_64.h>
#include <llvm/ExecutionEngine/Orc/AbsoluteSymbols.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/EHFrameRegistrationPlugin.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>
#include <llvm/ExecutionEngine/Orc/Shared/AllocationActions.h>
#include <llvm/ExecutionEngine/Orc/Shared/MemoryFlags.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/SmallVectorMemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>

#include "llvmvm/ir/loader.h"
#include "llvmvm/ir/passes.h"

extern "C" void* llvmvm_lazy_resolve(uint32_t slot_id);
extern "C" void __llvmvm_lazy_resolve_asm();

// Exact x86_64 SysV ABI lazy-compile resolver trampoline:
// Entered via TrampolineTable's 16-byte per-slot lazy stub:
//   endbr64; push imm32(slot_id); jmp [rip + disp32] -> __llvmvm_lazy_resolve_asm
// Entry invariants: [rsp+0] = uint64_t(slot_id), [rsp+8] = caller ret_addr, rsp % 16 == 0.
// Preserves ALL SysV ABI integer/varargs/static-chain/XMM registers & stack arguments,
// resolves & caches the real function body, and tail-jumps via `ret` with zero stack frame!
asm(
    ".text\n"
    ".globl __llvmvm_lazy_resolve_asm\n"
    ".type __llvmvm_lazy_resolve_asm, @function\n"
    ".p2align 4\n"
    "__llvmvm_lazy_resolve_asm:\n"
    "  .cfi_startproc\n"
    "  endbr64\n"
    "  .cfi_def_cfa_offset 16\n"
    "  pushq %rbp\n"
    "  .cfi_adjust_cfa_offset 8\n"
    "  .cfi_rel_offset %rbp, 0\n"
    "  movq %rsp, %rbp\n"
    "  .cfi_def_cfa_register %rbp\n"
    "  pushq %rax\n"
    "  pushq %rdi\n"
    "  pushq %rsi\n"
    "  pushq %rdx\n"
    "  pushq %rcx\n"
    "  pushq %r8\n"
    "  pushq %r9\n"
    "  pushq %r10\n"
    "  pushq %r11\n"
    "  subq $128, %rsp\n"
    "  movaps %xmm0, 0x00(%rsp)\n"
    "  movaps %xmm1, 0x10(%rsp)\n"
    "  movaps %xmm2, 0x20(%rsp)\n"
    "  movaps %xmm3, 0x30(%rsp)\n"
    "  movaps %xmm4, 0x40(%rsp)\n"
    "  movaps %xmm5, 0x50(%rsp)\n"
    "  movaps %xmm6, 0x60(%rsp)\n"
    "  movaps %xmm7, 0x70(%rsp)\n"
    "  movl 8(%rbp), %edi\n"
    "  call llvmvm_lazy_resolve@PLT\n"
    "  movq %rax, 8(%rbp)\n"
    "  movaps 0x00(%rsp), %xmm0\n"
    "  movaps 0x10(%rsp), %xmm1\n"
    "  movaps 0x20(%rsp), %xmm2\n"
    "  movaps 0x30(%rsp), %xmm3\n"
    "  movaps 0x40(%rsp), %xmm4\n"
    "  movaps 0x50(%rsp), %xmm5\n"
    "  movaps 0x60(%rsp), %xmm6\n"
    "  movaps 0x70(%rsp), %xmm7\n"
    "  addq $128, %rsp\n"
    "  popq %r11\n"
    "  popq %r10\n"
    "  popq %r9\n"
    "  popq %r8\n"
    "  popq %rcx\n"
    "  popq %rdx\n"
    "  popq %rsi\n"
    "  popq %rdi\n"
    "  popq %rax\n"
    "  popq %rbp\n"
    "  .cfi_def_cfa %rsp, 16\n"
    "  ret\n"
    "  .cfi_endproc\n"
    ".size __llvmvm_lazy_resolve_asm, .-__llvmvm_lazy_resolve_asm\n"
    ".previous\n"
);

namespace llvmvm::jit {

namespace {

std::once_flag g_llvm_target_init_once;

void initLlvmX86TargetOnce() {
  std::call_once(g_llvm_target_init_once, []() {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
  });
}

std::string llvmErrToString(llvm::Error err) {
  std::string out;
  llvm::handleAllErrors(std::move(err), [&](const llvm::ErrorInfoBase& info) {
    if (!out.empty()) out.append("; ");
    out.append(info.message());
  });
  return out;
}

int memProtToPosix(llvm::orc::MemProt mp) {
  const auto bits = static_cast<unsigned>(mp);
  int prot = PROT_NONE;
  if (bits & static_cast<unsigned>(llvm::orc::MemProt::Read)) {
    prot |= PROT_READ;
  }
  if (bits & static_cast<unsigned>(llvm::orc::MemProt::Write)) {
    prot |= PROT_WRITE;
  }
  if (bits & static_cast<unsigned>(llvm::orc::MemProt::Exec)) {
    prot |= PROT_EXEC;
  }
  return prot;
}

llvm::CodeGenOptLevel toCodeGenOptLevel(uint8_t lvl) {
  switch (lvl) {
    case 0: return llvm::CodeGenOptLevel::None;
    case 1: return llvm::CodeGenOptLevel::Less;
    case 2: return llvm::CodeGenOptLevel::Default;
    default: return llvm::CodeGenOptLevel::Aggressive;
  }
}

bool isStandardElfSection(llvm::StringRef name) {
  if (name.empty()) return true;
  if (name.starts_with(".text") || name.starts_with(".rodata") ||
      name.starts_with(".data") || name.starts_with(".bss") ||
      name.starts_with(".eh_frame") || name.starts_with(".gcc_except_table") ||
      name.starts_with(".debug_") || name.starts_with(".note") ||
      name.starts_with(".comment") || name.starts_with(".init_array") ||
      name.starts_with(".fini_array") || name.starts_with(".ctors") ||
      name.starts_with(".dtors") || name.starts_with("$__") ||
      name.starts_with(".got") || name.starts_with(".plt") ||
      name.starts_with(".tdata") || name.starts_with(".tbss") ||
      name.starts_with(".rela") || name.starts_with(".rel") ||
      name.starts_with(".crel") || name.starts_with(".llvm") ||
      name == ".symtab" || name == ".strtab" || name == ".shstrtab" ||
      name == ".group" ||
      // Chromium ProtectedMemory is physically allocated in VMArenaJITLinkMemoryManager's
      // dedicated page-aligned dual-mapped slab (never copied into a side buffer), and
      // protected_memory_buffer is its normal RW guard section.
      name == "protected_memory" || name == "protected_memory_buffer") {
    return true;
  }
  return false;
}

bool parseInitArrayPriority(llvm::StringRef sec_name, uint32_t* prio_out) {
  if (sec_name == ".init_array") {
    *prio_out = 65535;
    return true;
  }
  if (sec_name.starts_with(".init_array.")) {
    uint32_t p = 65535;
    if (!sec_name.substr(12).getAsInteger(10, p)) {
      *prio_out = p;
      return true;
    }
  }
  return false;
}

// ============================================================================
// VMArena-backed JITLinkMemoryManager
// ============================================================================
// Allocates all JIT code, ROData, data, GOT, and PLT stubs inside VMArena's
// contiguous 2 GiB VA slab so every 32-bit PC-relative relocation between JIT
// code, ROData, TrampolineTable RX stubs, and DispatchTable RW slots stays
// strictly within +-2 GiB under Reloc::PIC_ + CodeModel::Small!
class VMArenaJITLinkMemoryManager final : public llvm::jitlink::JITLinkMemoryManager {
 public:
  // Dedicated 2 MiB contiguous page-aligned slab inside VMArena for Chromium's
  // `protected_memory` ELF section (supports lazy module loading, mprotect RO/RW
  // toggling via AutoWritableMemory, and race-free JITLink writes via a permanent
  // RW memfd alias).
  static constexpr size_t kProtectedMemorySlabSize = 2 * 1024 * 1024;

  explicit VMArenaJITLinkMemoryManager(VMArena* arena)
      : arena_(arena),
        page_size_(static_cast<size_t>(::sysconf(_SC_PAGESIZE))) {}

  ~VMArenaJITLinkMemoryManager() override {
    if (pm_rw_alias_ && pm_rw_alias_ != MAP_FAILED) {
      ::munmap(pm_rw_alias_, pm_size_);
      pm_rw_alias_ = nullptr;
    }
    if (pm_memfd_ >= 0) {
      ::close(pm_memfd_);
      pm_memfd_ = -1;
    }
    if (pm_base_ && pm_size_ > 0 && arena_) {
      (void)arena_->freeJitPages(pm_base_, pm_size_);
      pm_base_ = nullptr;
    }
  }

  Error initProtectedMemorySlab() {
    std::lock_guard<std::mutex> lock(pm_mu_);
    if (pm_base_) return Error::success();

    auto res = arena_->allocateJitPages(kProtectedMemorySlabSize, page_size_);
    if (!res.ok()) {
      return Error::make(ErrorCode::InternalError,
                         "VMArena allocateJitPages(protected_memory) failed: " +
                             res.error().message);
    }
    char* guest_base = static_cast<char*>(res.value());

    int fd = -1;
#if defined(SYS_memfd_create)
    fd = static_cast<int>(
        ::syscall(SYS_memfd_create, "llvmvm_protected_memory", MFD_CLOEXEC));
#endif
    if (fd >= 0) {
      if (::ftruncate(fd, static_cast<off_t>(kProtectedMemorySlabSize)) == 0) {
        void* rw = ::mmap(nullptr, kProtectedMemorySlabSize,
                          PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (rw != MAP_FAILED) {
          // Guest-visible mapping starts PROT_READ|PROT_WRITE (matching ld.lld on Linux)
          // so AutoWritableMemoryInitializer() can reset WriterData::writers = 0 and then
          // call SetProtectedSectionReadOnly() -> mprotect(pm_base_, 2 MiB, PROT_READ).
          void* guest = ::mmap(guest_base, kProtectedMemorySlabSize,
                               PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED, fd, 0);
          if (guest == guest_base) {
            pm_memfd_ = fd;
            pm_base_ = guest_base;
            pm_rw_alias_ = static_cast<char*>(rw);
            pm_size_ = kProtectedMemorySlabSize;
            // Reserve page 0 as a sentinel page so CheckMemoryReadOnly(pm_base_)
            // accurately tracks whether AutoWritableMemoryInitializer has locked
            // the section without ever colliding with an object page!
            pm_next_offset_ = page_size_;
            pm_creator_pid_ = static_cast<int32_t>(::getpid());
            return Error::success();
          }
          ::munmap(rw, kProtectedMemorySlabSize);
        }
      }
      ::close(fd);
    }

    // Fallback if memfd_create is unavailable: use guest_base directly.
    std::memset(guest_base, 0, kProtectedMemorySlabSize);
    pm_base_ = guest_base;
    pm_rw_alias_ = guest_base;
    pm_size_ = kProtectedMemorySlabSize;
    pm_next_offset_ = page_size_;
    pm_creator_pid_ = static_cast<int32_t>(::getpid());
    return Error::success();
  }

  void* protectedMemoryStart() const { return pm_base_; }
  void* protectedMemoryEnd() const {
    return pm_base_ ? (pm_base_ + pm_size_) : nullptr;
  }

  void reinitAfterForkChild() {
    std::lock_guard<std::mutex> lock(pm_mu_);
    ensurePmForkPrivateLocked();
  }

  struct SegmentRecord {
    void* addr = nullptr;
    size_t size = 0;
    llvm::orc::MemProt prot = llvm::orc::MemProt::Read;
  };

  struct FinalizedAllocRecord {
    void* std_base = nullptr;
    size_t std_size = 0;
    std::vector<llvm::orc::shared::WrapperFunctionCall> dealloc_actions;
  };

  class VMArenaInFlightAlloc final : public InFlightAlloc {
   public:
    VMArenaInFlightAlloc(VMArenaJITLinkMemoryManager& mgr,
                         llvm::jitlink::LinkGraph& G,
                         void* std_base,
                         size_t std_size,
                         void* fin_base,
                         size_t fin_size,
                         std::vector<SegmentRecord> std_segs)
        : mgr_(mgr),
          graph_(&G),
          std_base_(std_base),
          std_size_(std_size),
          fin_base_(fin_base),
          fin_size_(fin_size),
          std_segs_(std::move(std_segs)) {}

    void finalize(OnFinalizedFunction OnFinalized) override {
      for (const auto& seg : std_segs_) {
        if (seg.size == 0) continue;
        if (auto err = mgr_.arena_->protectPages(seg.addr, seg.size,
                                                 memProtToPosix(seg.prot));
            err) {
          OnFinalized(llvm::make_error<llvm::StringError>(
              "VMArena protectPages failed: " + err.message,
              llvm::inconvertibleErrorCode()));
          return;
        }
      }

      // Execute JITLink allocation actions (e.g. EHFrameRegistrationPlugin __register_frame).
      auto dealloc_actions =
          llvm::orc::shared::runFinalizeActions(graph_->allocActions());
      if (!dealloc_actions) {
        OnFinalized(dealloc_actions.takeError());
        return;
      }

      if (fin_base_ && fin_size_ > 0) {
        (void)mgr_.arena_->freeJitPages(fin_base_, fin_size_);
        fin_base_ = nullptr;
        fin_size_ = 0;
      }

      auto* rec = new FinalizedAllocRecord();
      rec->std_base = std_base_;
      rec->std_size = std_size_;
      rec->dealloc_actions = std::move(*dealloc_actions);
      std_base_ = nullptr;
      std_size_ = 0;

      OnFinalized(FinalizedAlloc(llvm::orc::ExecutorAddr::fromPtr(rec)));
    }

    void abandon(OnAbandonedFunction OnAbandoned) override {
      if (fin_base_ && fin_size_ > 0) {
        (void)mgr_.arena_->freeJitPages(fin_base_, fin_size_);
        fin_base_ = nullptr;
        fin_size_ = 0;
      }
      if (std_base_ && std_size_ > 0) {
        (void)mgr_.arena_->freeJitPages(std_base_, std_size_);
        std_base_ = nullptr;
        std_size_ = 0;
      }
      OnAbandoned(llvm::Error::success());
    }

   private:
    VMArenaJITLinkMemoryManager& mgr_;
    llvm::jitlink::LinkGraph* graph_ = nullptr;
    void* std_base_ = nullptr;
    size_t std_size_ = 0;
    void* fin_base_ = nullptr;
    size_t fin_size_ = 0;
    std::vector<SegmentRecord> std_segs_;
  };

  void allocate(const llvm::jitlink::JITLinkDylib* /*JD*/,
                llvm::jitlink::LinkGraph& G,
                OnAllocatedFunction OnAllocated) override {
    // Detach any `protected_memory` section from BasicLayout so it is never merged
    // with normal `.data`/`.rodata` pages and is physically placed inside our dedicated
    // contiguous `[pm_base_, pm_base_ + pm_size_)` slab!
    std::vector<llvm::jitlink::Section*> pm_secs;
    std::vector<llvm::orc::MemLifetime> pm_orig_lifetimes;
    if (pm_base_ && pm_rw_alias_) {
      for (auto& Sec : G.sections()) {
        if (Sec.getName() == "protected_memory" && !Sec.blocks().empty() &&
            Sec.getMemLifetime() != llvm::orc::MemLifetime::NoAlloc) {
          pm_secs.push_back(&Sec);
          pm_orig_lifetimes.push_back(Sec.getMemLifetime());
          Sec.setMemLifetime(llvm::orc::MemLifetime::NoAlloc);
        }
      }
    }

    llvm::jitlink::BasicLayout BL(G);

    for (size_t i = 0; i < pm_secs.size(); ++i) {
      pm_secs[i]->setMemLifetime(pm_orig_lifetimes[i]);
    }

    auto seg_sizes = BL.getContiguousPageBasedLayoutSizes(page_size_);
    if (!seg_sizes) {
      OnAllocated(seg_sizes.takeError());
      return;
    }

    void* std_base = nullptr;
    if (seg_sizes->StandardSegs > 0) {
      auto res = arena_->allocateJitPages(seg_sizes->StandardSegs, page_size_);
      if (!res.ok()) {
        OnAllocated(llvm::make_error<llvm::StringError>(
            "VMArena allocateJitPages(standard) failed: " + res.error().message,
            llvm::inconvertibleErrorCode()));
        return;
      }
      std_base = res.value();
    }

    void* fin_base = nullptr;
    if (seg_sizes->FinalizeSegs > 0) {
      auto res = arena_->allocateJitPages(seg_sizes->FinalizeSegs, page_size_);
      if (!res.ok()) {
        if (std_base) (void)arena_->freeJitPages(std_base, seg_sizes->StandardSegs);
        OnAllocated(llvm::make_error<llvm::StringError>(
            "VMArena allocateJitPages(finalize) failed: " + res.error().message,
            llvm::inconvertibleErrorCode()));
        return;
      }
      fin_base = res.value();
    }

    auto* next_std = static_cast<char*>(std_base);
    auto* next_fin = static_cast<char*>(fin_base);
    std::vector<SegmentRecord> std_segs;

    for (auto& [ag, seg] : BL.segments()) {
      const size_t seg_total =
          llvm::alignTo(seg.ContentSize + seg.ZeroFillSize, page_size_);
      char* dst = nullptr;
      if (ag.getMemLifetime() == llvm::orc::MemLifetime::Standard) {
        dst = next_std;
        next_std += seg_total;
        std_segs.push_back({dst, seg_total, ag.getMemProt()});
      } else {
        dst = next_fin;
        next_fin += seg_total;
      }
      seg.Addr = llvm::orc::ExecutorAddr::fromPtr(dst);
      seg.WorkingMem = dst;
      if (seg.ZeroFillSize > 0) {
        std::memset(dst + seg.ContentSize, 0, seg.ZeroFillSize);
      }
    }

    if (auto err = BL.apply()) {
      if (fin_base) (void)arena_->freeJitPages(fin_base, seg_sizes->FinalizeSegs);
      if (std_base) (void)arena_->freeJitPages(std_base, seg_sizes->StandardSegs);
      OnAllocated(std::move(err));
      return;
    }

    // Place `protected_memory` blocks directly into our dual-mapped slab:
    // - Guest address (`B->setAddress`) lives inside `[pm_base_, pm_base_ + pm_size_)`
    // - JITLink working memory (`B->setMutableContent`) writes through `pm_rw_alias_`,
    //   so guest page protections (`PROT_READ` after AutoWritableMemoryInitializer) are
    //   NEVER weakened or raced by concurrent lazy module linking!
    if (!pm_secs.empty()) {
      if (auto err = allocateProtectedMemoryBlocks(pm_secs)) {
        if (fin_base) (void)arena_->freeJitPages(fin_base, seg_sizes->FinalizeSegs);
        if (std_base) (void)arena_->freeJitPages(std_base, seg_sizes->StandardSegs);
        OnAllocated(std::move(err));
        return;
      }
    }

    OnAllocated(std::make_unique<VMArenaInFlightAlloc>(
        *this, G, std_base, seg_sizes->StandardSegs, fin_base,
        seg_sizes->FinalizeSegs, std::move(std_segs)));
  }

  void deallocate(std::vector<FinalizedAlloc> Allocs,
                  OnDeallocatedFunction OnDeallocated) override {
    llvm::Error combined = llvm::Error::success();
    // Run dealloc actions in reverse order per JITLinkMemoryManager contract.
    for (auto it = Allocs.rbegin(); it != Allocs.rend(); ++it) {
      auto addr = it->release();
      if (!addr) continue;
      auto* rec = addr.toPtr<FinalizedAllocRecord*>();
      if (!rec) continue;
      if (auto err = llvm::orc::shared::runDeallocActions(rec->dealloc_actions)) {
        combined = llvm::joinErrors(std::move(combined), std::move(err));
      }
      if (rec->std_base && rec->std_size > 0) {
        (void)arena_->freeJitPages(rec->std_base, rec->std_size);
      }
      delete rec;
    }
    OnDeallocated(std::move(combined));
  }

 private:
  bool isProtectedMemoryLockedUnlocked() const {
    if (!pm_base_) return false;
    errno = 0;
    int r = ::getrlimit(RLIMIT_NPROC,
                        reinterpret_cast<struct rlimit*>(pm_base_));
    return (r == -1 && errno == EFAULT);
  }

  void ensurePmForkPrivateLocked() {
    if (pm_memfd_ < 0 || !pm_base_ || !pm_rw_alias_ || pm_rw_alias_ == pm_base_) {
      return;
    }
    const int32_t cur_pid = static_cast<int32_t>(::getpid());
    if (cur_pid == pm_creator_pid_) return;

#if defined(SYS_memfd_create)
    const bool was_ro = isProtectedMemoryLockedUnlocked();
    int new_fd = static_cast<int>(
        ::syscall(SYS_memfd_create, "llvmvm_protected_memory", MFD_CLOEXEC));
    if (new_fd < 0) return;
    if (::ftruncate(new_fd, static_cast<off_t>(pm_size_)) != 0) {
      ::close(new_fd);
      return;
    }
    void* new_rw = ::mmap(nullptr, pm_size_, PROT_READ | PROT_WRITE,
                          MAP_SHARED, new_fd, 0);
    if (new_rw == MAP_FAILED) {
      ::close(new_fd);
      return;
    }
    if (pm_next_offset_ > 0) {
      std::memcpy(new_rw, pm_rw_alias_, pm_next_offset_);
    }
    const int guest_prot = was_ro ? PROT_READ : (PROT_READ | PROT_WRITE);
    void* new_guest = ::mmap(pm_base_, pm_size_, guest_prot,
                             MAP_SHARED | MAP_FIXED, new_fd, 0);
    if (new_guest != pm_base_) {
      ::munmap(new_rw, pm_size_);
      ::close(new_fd);
      return;
    }
    ::munmap(pm_rw_alias_, pm_size_);
    ::close(pm_memfd_);
    pm_memfd_ = new_fd;
    pm_rw_alias_ = static_cast<char*>(new_rw);
    pm_creator_pid_ = cur_pid;
#endif
  }

  llvm::Error allocateProtectedMemoryBlocks(
      const std::vector<llvm::jitlink::Section*>& pm_secs) {
    struct PlacedBlock {
      llvm::jitlink::Block* block = nullptr;
      size_t offset = 0;
    };
    std::vector<PlacedBlock> placed;
    size_t cur_off = 0;
    size_t max_align = page_size_;

    for (auto* Sec : pm_secs) {
      for (auto* B : Sec->blocks()) {
        uint64_t align = std::max<uint64_t>(1, B->getAlignment());
        uint64_t align_off = B->getAlignmentOffset();
        max_align = std::max<size_t>(max_align, static_cast<size_t>(align));
        uint64_t rem = cur_off % align;
        if (rem != align_off) {
          cur_off += (align_off >= rem) ? (align_off - rem)
                                        : (align - rem + align_off);
        }
        placed.push_back({B, cur_off});
        cur_off += B->getSize();
      }
    }
    if (placed.empty()) return llvm::Error::success();

    const size_t chunk_size = llvm::alignTo(std::max<size_t>(cur_off, 1), page_size_);
    size_t base_off = 0;
    {
      std::lock_guard<std::mutex> lock(pm_mu_);
      ensurePmForkPrivateLocked();
      size_t aligned_base = llvm::alignTo(pm_next_offset_, max_align);
      if (aligned_base + chunk_size > pm_size_) {
        return llvm::make_error<llvm::StringError>(
            "VMArenaJITLinkMemoryManager: protected_memory slab exhausted (" +
                std::to_string(pm_size_) + " bytes)",
            llvm::inconvertibleErrorCode());
      }
      base_off = aligned_base;
      pm_next_offset_ = aligned_base + chunk_size;
    }

    // Write initial bytes via permanent RW alias (or temporary RW mprotect in fallback mode).
    const bool using_fallback = (pm_rw_alias_ == pm_base_);
    bool fallback_was_ro = false;
    if (using_fallback) {
      fallback_was_ro = isProtectedMemoryLockedUnlocked();
      if (fallback_was_ro) {
        ::mprotect(pm_base_ + base_off, chunk_size, PROT_READ | PROT_WRITE);
      }
    }

    std::memset(pm_rw_alias_ + base_off, 0, chunk_size);
    for (const auto& pb : placed) {
      char* guest_addr = pm_base_ + base_off + pb.offset;
      char* work_addr = pm_rw_alias_ + base_off + pb.offset;
      pb.block->setAddress(llvm::orc::ExecutorAddr::fromPtr(guest_addr));
      if (!pb.block->isZeroFill()) {
        auto content = pb.block->getContent();
        if (!content.empty()) {
          std::memcpy(work_addr, content.data(), content.size());
        }
        pb.block->setMutableContent(
            llvm::MutableArrayRef<char>(work_addr, content.size()));
      }
    }

    if (using_fallback && fallback_was_ro) {
      ::mprotect(pm_base_ + base_off, chunk_size, PROT_READ);
    }
    return llvm::Error::success();
  }

  VMArena* arena_ = nullptr;
  size_t page_size_ = 4096;

  std::mutex pm_mu_;
  int pm_memfd_ = -1;
  char* pm_base_ = nullptr;
  char* pm_rw_alias_ = nullptr;
  size_t pm_size_ = 0;
  size_t pm_next_offset_ = 0;
  int32_t pm_creator_pid_ = 0;
};

// ============================================================================
// Compilation Output for a Single Bitcode Module (Thread-Safe, Lock-Free)
// ============================================================================
struct CompiledBitcodeObject {
  std::unique_ptr<llvm::MemoryBuffer> object_buffer;
  hotswap::ModuleMetadataExtract metadata;
  ir::RewriteResult rewrite;
  bool from_cache = false;
};

Result<std::unique_ptr<llvm::MemoryBuffer>> emitObjectFromModule(
    llvm::Module& M,
    const std::string& target_triple,
    const std::string& target_cpu,
    uint8_t codegen_opt_level,
    bool use_emulated_tls) {
  initLlvmX86TargetOnce();

  std::string err_str;
  llvm::Triple triple(target_triple);
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, err_str);
  if (!target) {
    return Error::make(ErrorCode::CompileError,
                       "TargetRegistry::lookupTarget failed for '" +
                           target_triple + "': " + err_str);
  }

  llvm::TargetOptions topts;
  topts.EmulatedTLS = use_emulated_tls;
  topts.FunctionSections = true;
  topts.DataSections = true;

  std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
      triple, target_cpu, "", topts, llvm::Reloc::PIC_, llvm::CodeModel::Small,
      toCodeGenOptLevel(codegen_opt_level)));
  if (!tm) {
    return Error::make(ErrorCode::CompileError,
                       "Failed to create X86 TargetMachine");
  }

  M.setDataLayout(tm->createDataLayout());
  if (M.getTargetTriple().empty()) {
    M.setTargetTriple(triple);
  }

  llvm::SmallVector<char, 0> obj_bytes;
  llvm::raw_svector_ostream os(obj_bytes);
  llvm::legacy::PassManager pm;
  if (tm->addPassesToEmitFile(pm, os, nullptr, llvm::CodeGenFileType::ObjectFile)) {
    return Error::make(ErrorCode::CompileError,
                       "TargetMachine cannot emit ELF object file");
  }
  pm.run(M);

  return std::unique_ptr<llvm::MemoryBuffer>(
      std::make_unique<llvm::SmallVectorMemoryBuffer>(
          std::move(obj_bytes), M.getModuleIdentifier(),
          /*RequiresNullTerminator=*/false));
}

}  // namespace

// ============================================================================
// JITEngine::Impl
// ============================================================================
struct JITEngine::Impl {
  struct GraphLinkContext {
    std::unique_ptr<llvm::MemoryBuffer> backing_buffer;
    std::string graph_name;
    std::string module_id;
    ModuleId manifest_module_id = kInvalidModuleId;
    GenerationId generation = 1;
    bool is_native_elf = false;
    std::vector<std::pair<std::string, std::string>> trampoline_bindings;

    // Optional capture for live hotswap (generation >= 2).
    bool capture_for_swap = false;
    std::unordered_map<std::string, void*> captured_symbols;
    std::vector<hotswap::CodeRange> captured_code_ranges;
    size_t captured_bytes = 0;

    struct PendingSlotUpdate {
      std::string canon_name;
      std::string body_name;
      SlotId slot = kInvalidSlotId;
      void* stub_addr = nullptr;
      void* target_addr = nullptr;
      Tier tier = Tier::Tier1Jit;
    };
    struct PendingMetaGlobal {
      std::string name;
      void* addr = nullptr;
      Tier tier = Tier::Tier1Jit;
    };

    // Stashed in PostFixupPasses and recorded in MetadataStore in notifyEmitted().
    // TrampolineTable slots stay armed with lazy_stub until resolveLazySlot(slot_id)
    // observes SymbolState::Ready for THAT SPECIFIC symbol's body (because LLVM 23's
    // LinkGraphLinkingLayer emits per-block SymbolDependenceGroups, so sibling
    // functions in the same LinkGraph can become Ready at different times!).
    std::vector<PendingSlotUpdate> pending_slot_updates;
    std::vector<PendingMetaGlobal> pending_meta_globals;

    // Captured native ELF .init_array* constructors: (priority, fn_ptr).
    std::vector<std::pair<uint32_t, void (*)()>> captured_init_array_ctors;
  };

  struct CustomSectionModPlan {
    ModuleId module_id = kInvalidModuleId;
    std::string graph_name;
    std::string trigger_sym;
    size_t size = 0;
    size_t align = 1;
    size_t assigned_offset = 0;
    bool copied = false;
    std::vector<uint8_t> stashed_bytes;
  };

  struct CustomSectionState {
    std::vector<CustomSectionModPlan> plans;
    void* start_ptr = nullptr;
    void* stop_ptr = nullptr;
    bool allocated = false;
  };

  enum class ModLoadState : uint8_t {
    NotLoaded = 0,
    Loading = 1,
    Loaded = 2,
    Failed = 3,
  };

  struct ModuleSlotState {
    ModLoadState state = ModLoadState::NotLoaded;
    std::thread::id loading_tid;
    Error last_error;
    std::vector<std::pair<uint32_t, std::string>> bitcode_ctors;
    std::vector<std::pair<uint32_t, void (*)()>> native_ctors;
  };

  // Custom JITLink Plugin wiring:
  // 1. Native ELF TLS ($__TLSINFO -> RuntimeShims unified per-thread table)
  // 2. TrampolineTable auto-wiring for gen 1 functions + MetadataStore live address recording
  // 3. Swap body & CodeRange capture for gen >= 2 hotswaps
  // 4. Custom section chunk tracking & native ELF .init_array* extraction
  // 5. LinkGraph backing buffer lifetime management
  class LLVMVMPlugin final : public llvm::orc::LinkGraphLinkingLayer::Plugin {
   public:
    explicit LLVMVMPlugin(JITEngine::Impl* owner) : owner_(owner) {}

    void modifyPassConfig(llvm::orc::MaterializationResponsibility& MR,
                          llvm::jitlink::LinkGraph& G,
                          llvm::jitlink::PassConfiguration& PassConfig) override {
      std::shared_ptr<GraphLinkContext> ctx;
      {
        std::lock_guard<std::mutex> lock(owner_->plugin_mu_);
        auto it = owner_->pending_graph_ctxs_.find(G.getName());
        if (it != owner_->pending_graph_ctxs_.end()) {
          ctx = it->second;
          // Key by &MR (unique per in-flight LinkGraph emission), NOT ResourceKey!
          // Multiple gen-1 graphs may share the default ResourceTracker key, so keying
          // by &MR guarantees emitting Graph A never drops Graph B's backing_buffer
          // while Graph B is paused in linkPhase2 resolving symbols from Graph A.
          owner_->inflight_buffers_[&MR] = ctx;
        }
      }

      // Pass 0 (MUST run BEFORE ELF_x86_64's built-in identifyELFSectionStartAndEndSymbols!):
      // Intercept external `__start_<sec>` / `__stop_<sec>` symbols so multi-module custom
      // sections resolve to our coalesced contiguous buffer rather than JITLink silently
      // binding them to just the single local TU's section!
      PassConfig.PostAllocationPasses.insert(
          PassConfig.PostAllocationPasses.begin(),
          [this](llvm::jitlink::LinkGraph& LG) -> llvm::Error {
            std::vector<llvm::jitlink::Symbol*> ext_snapshot(
                LG.external_symbols().begin(), LG.external_symbols().end());
            for (auto* Sym : ext_snapshot) {
              if (!Sym->hasName() || (*Sym->getName()).empty()) continue;
              std::string_view name(*Sym->getName());
              bool is_start = name.starts_with("__start_");
              bool is_stop = !is_start && name.starts_with("__stop_");
              if (!is_start && !is_stop) continue;
              std::string sec_name(is_start ? name.substr(8) : name.substr(7));
              auto bounds = owner_->synthesizeCustomSection(sec_name);
              if (!bounds) continue;
              void* target = is_start ? bounds->first : bounds->second;
              LG.makeAbsolute(*Sym, llvm::orc::ExecutorAddr::fromPtr(target));
            }
            return llvm::Error::success();
          });

      // Pass A: Native ELF TLS ($__TLSINFO) registration after allocation, before fixups.
      PassConfig.PostAllocationPasses.push_back(
          [](llvm::jitlink::LinkGraph& LG) -> llvm::Error {
            auto* tls_sec = LG.findSectionByName("$__TLSINFO");
            if (!tls_sec) return llvm::Error::success();

            for (auto* B : tls_sec->blocks()) {
              if (B->getSize() < 16) continue;
              llvm::jitlink::Symbol* target_sym = nullptr;
              for (const auto& E : B->edges()) {
                if (E.getOffset() == 8) {
                  target_sym = &E.getTarget();
                  break;
                }
              }
              if (!target_sym || !target_sym->isDefined()) continue;

              size_t sz = target_sym->getSize();
              if (sz == 0) sz = target_sym->getBlock().getSize();
              size_t align = static_cast<size_t>(target_sym->getBlock().getAlignment());
              bool is_zero_fill = target_sym->getBlock().isZeroFill();
              void* templ_addr = target_sym->getAddress().toPtr<void*>();

              uint64_t slot_id = 0;
              if (target_sym->hasName() && !(*target_sym->getName()).empty()) {
                void* ctrl = RuntimeShims::registerSharedNativeTlsSymbol(
                    *target_sym->getName(), templ_addr, sz, align, is_zero_fill);
                // Slot index is stored at offset 16 (3rd word) of EmuTlsControl.
                // Read back via descriptor: registerNativeTlsDescriptor returns slot_id,
                // or read directly from ctrl's 3rd uintptr_t word!
                auto* words = static_cast<uint64_t*>(ctrl);
                slot_id = words[2];
              } else {
                slot_id = RuntimeShims::registerNativeTlsDescriptor(
                    templ_addr, sz, align, is_zero_fill);
              }

              auto content = B->getMutableContent(LG);
              std::memcpy(content.data(), &slot_id, sizeof(uint64_t));
            }
            return llvm::Error::success();
          });

      // Pass B: PostFixupPasses — wire gen 1 trampolines, record MetadataStore live addresses,
      // capture swap body addresses/code ranges, custom sections, and native .init_array*.
      PassConfig.PostFixupPasses.push_back(
          [this, ctx](llvm::jitlink::LinkGraph& LG) -> llvm::Error {
            // Collect code ranges, custom sections, and native .init_array* constructors.
            for (auto& Sec : LG.sections()) {
              llvm::jitlink::SectionRange R(Sec);
              if (R.empty()) continue;

              if (static_cast<unsigned>(Sec.getMemProt()) &
                  static_cast<unsigned>(llvm::orc::MemProt::Exec)) {
                hotswap::CodeRange cr{R.getStart().getValue(),
                                      R.getEnd().getValue()};
                if (ctx) {
                  ctx->captured_code_ranges.push_back(cr);
                  ctx->captured_bytes += R.getSize();
                }
              }

              uint32_t init_prio = 65535;
              if (ctx && ctx->is_native_elf &&
                  parseInitArrayPriority(Sec.getName(), &init_prio)) {
                const size_t count = R.getSize() / sizeof(void*);
                auto* ptrs = R.getStart().toPtr<void (**)(void)>();
                for (size_t i = 0; i < count; ++i) {
                  if (ptrs[i]) {
                    ctx->captured_init_array_ctors.emplace_back(init_prio,
                                                                ptrs[i]);
                  }
                }
              }

              if (!isStandardElfSection(Sec.getName())) {
                std::vector<uint8_t> bytes;
                for (auto* B : Sec.blocks()) {
                  size_t ba = std::max<size_t>(1, static_cast<size_t>(B->getAlignment()));
                  size_t aligned = llvm::alignTo(bytes.size(), ba);
                  if (aligned > bytes.size()) bytes.resize(aligned, 0);
                  if (B->isZeroFill()) {
                    bytes.resize(bytes.size() + B->getSize(), 0);
                  } else {
                    const auto* src = B->getAddress().toPtr<const uint8_t*>();
                    bytes.insert(bytes.end(), src, src + B->getSize());
                  }
                }
                if (!bytes.empty()) {
                  std::lock_guard<std::mutex> lock(owner_->plugin_mu_);
                  auto& cstate = owner_->custom_sections_[Sec.getName().str()];
                  const std::string gname = ctx ? ctx->graph_name : LG.getName();
                  for (auto& plan : cstate.plans) {
                    if (plan.graph_name == gname) {
                      if (cstate.allocated && cstate.start_ptr) {
                        size_t n = std::min(bytes.size(), plan.size);
                        std::memcpy(
                            static_cast<uint8_t*>(cstate.start_ptr) +
                                plan.assigned_offset,
                            bytes.data(), n);
                        plan.copied = true;
                      } else {
                        plan.stashed_bytes = std::move(bytes);
                      }
                      break;
                    }
                  }
                }
              }
            }

            if (!ctx) return llvm::Error::success();

            // Propagate any native ELF .init_array* ctors back to ModuleSlotState.
            if (ctx->is_native_elf &&
                ctx->manifest_module_id != kInvalidModuleId &&
                !ctx->captured_init_array_ctors.empty()) {
              std::lock_guard<std::mutex> lock(owner_->mod_mu_);
              auto& st = owner_->mod_states_[ctx->manifest_module_id];
              st.native_ctors = ctx->captured_init_array_ctors;
            }

            // Build fast lookup from defined symbol name -> executor address in LG.
            std::unordered_map<std::string_view, void*> defined_addrs;
            for (auto* Sym : LG.defined_symbols()) {
              if (!Sym->hasName() || (*Sym->getName()).empty()) continue;
              std::string_view sname(*Sym->getName());
              void* addr = Sym->getAddress().toPtr<void*>();
              defined_addrs[sname] = addr;
              if (ctx->capture_for_swap) {
                ctx->captured_symbols[std::string(sname)] = addr;
              }
            }

            // Gen 1: prepare TrampolineTable dispatch updates & MetadataStore bindings,
            // but DO NOT publish them into TrampolineTable until notifyEmitted() runs
            // AFTER InFlightAlloc::finalize() has mprotect'd code pages to PROT_READ|PROT_EXEC!
            if (ctx->generation == 1 && !ctx->capture_for_swap) {
              for (const auto& [canon_name, body_name] : ctx->trampoline_bindings) {
                auto bit = defined_addrs.find(body_name);
                if (bit == defined_addrs.end()) continue;
                void* body_addr = bit->second;

                auto slot_opt = owner_->trampolines_->lookupSlot(canon_name);
                if (!slot_opt) continue;
                SlotId slot = *slot_opt;
                void* stub_addr = owner_->trampolines_->getStubAddr(slot);

                void* target_addr = body_addr;
                Tier tier = Tier::Tier1Jit;
                if (owner_->tier0_provider_) {
                  if (void* t0 = owner_->tier0_provider_(canon_name, ctx->module_id)) {
                    target_addr = t0;
                    tier = Tier::Tier0Interp;
                  }
                }

                ctx->pending_slot_updates.push_back(
                    {canon_name, body_name, slot, stub_addr, target_addr, tier});
              }

              // Record live addresses of non-versioned data/vtable/RTTI/TLS/native symbols in MetadataStore.
              if (owner_->metadata_) {
                const Tier t =
                    ctx->is_native_elf ? Tier::NativeElf : Tier::Tier1Jit;
                for (const auto& [sname, addr] : defined_addrs) {
                  if (sname.find("$llvmvm_v") != std::string_view::npos) continue;
                  ctx->pending_meta_globals.push_back(
                      {std::string(sname), addr, t});
                }
              }
            }

            return llvm::Error::success();
          });
    }

    llvm::Error notifyEmitted(
        llvm::orc::MaterializationResponsibility& MR) override {
      std::shared_ptr<GraphLinkContext> ctx;
      std::vector<GraphLinkContext::PendingMetaGlobal> meta_globals;
      struct MetaFnRecord {
        std::string canon_name;
        SlotId slot;
        void* stub_addr;
        void* target_addr;
        Tier tier;
      };
      std::vector<MetaFnRecord> meta_fns;

      {
        std::lock_guard<std::mutex> lock(owner_->plugin_mu_);
        auto it = owner_->inflight_buffers_.find(&MR);
        if (it != owner_->inflight_buffers_.end()) {
          ctx = std::move(it->second);
          if (ctx) {
            ctx->backing_buffer.reset();
            owner_->pending_graph_ctxs_.erase(ctx->graph_name);
            meta_globals = std::move(ctx->pending_meta_globals);
            ctx->pending_meta_globals.clear();

            // CRITICAL: LLVM 23's LinkGraphLinkingLayer invokes Plugin::notifyEmitted(MR)
            // BEFORE ExecutionSession::OL_notifyEmitted(MR, SymbolDependenceGroup), AND
            // emits per-block SymbolDependenceGroups (plus zero-dependency Residual nodes
            // for absolute canonical symbols). At this point, transitive dependencies of
            // individual functions (e.g. split-LTO `#1` `_ZTV` vtables) may still be in
            // linkPhase2/linkPhase3 with zeroed un-relocated memory!
            // Therefore NEVER upgrade TrampolineTable slots from lazy_stub here (and NEVER
            // batch-patch sibling slots when one function becomes Ready): each slot is
            // upgraded strictly individually inside resolveLazySlot(slot_id) after
            // lookupAll(body_sym) returns SymbolState::Ready for THAT specific body!
            if (!ctx->pending_slot_updates.empty()) {
              meta_fns.reserve(ctx->pending_slot_updates.size());
              for (const auto& u : ctx->pending_slot_updates) {
                meta_fns.push_back(
                    {u.canon_name, u.slot, u.stub_addr, u.target_addr, u.tier});
              }
              ctx->pending_slot_updates.clear();
            }
          }
          owner_->inflight_buffers_.erase(it);
        }
      }

      if (ctx) {
        // Fallback only if lazy stubs were unavailable (slot == nullptr); never bypass
        // lazy_stub before SymbolState::Ready!
        for (const auto& mf : meta_fns) {
          void* cur = owner_->trampolines_->getTarget(mf.slot);
          if (cur == nullptr) {
            owner_->trampolines_->casTarget(mf.slot, nullptr, mf.target_addr);
          }
          if (owner_->metadata_) {
            void* live_target = owner_->trampolines_->getTarget(mf.slot);
            if (!live_target || owner_->trampolines_->isLazyStub(live_target)) {
              live_target = mf.target_addr;
            }
            owner_->metadata_->updateSymbolBinding(
                mf.canon_name, mf.slot, mf.stub_addr, live_target, mf.tier, 1);
          }
        }
        if (owner_->metadata_) {
          for (const auto& g : meta_globals) {
            owner_->metadata_->updateSymbolBinding(
                g.name, kInvalidSlotId, g.addr, g.addr, g.tier, 1);
            // For EmulatedTLS control blocks `__emutls_v.<orig>`, also bind `<orig>`
            // so MetadataStore::collectPreservedGlobals preserves thread_locals by
            // their source symbol name!
            if (g.name.starts_with("__emutls_v.")) {
              owner_->metadata_->updateSymbolBinding(
                  g.name.substr(11), kInvalidSlotId, g.addr, g.addr, g.tier, 1);
            }
          }
        }
      }
      return llvm::Error::success();
    }

    llvm::Error notifyFailed(
        llvm::orc::MaterializationResponsibility& MR) override {
      std::lock_guard<std::mutex> lock(owner_->plugin_mu_);
      auto it = owner_->inflight_buffers_.find(&MR);
      if (it != owner_->inflight_buffers_.end()) {
        if (it->second) {
          it->second->backing_buffer.reset();
          it->second->pending_slot_updates.clear();
          it->second->pending_meta_globals.clear();
          owner_->pending_graph_ctxs_.erase(it->second->graph_name);
        }
        owner_->inflight_buffers_.erase(it);
      }
      return llvm::Error::success();
    }

    llvm::Error notifyRemovingResources(llvm::orc::JITDylib&,
                                        llvm::orc::ResourceKey) override {
      return llvm::Error::success();
    }

    void notifyTransferringResources(llvm::orc::JITDylib&,
                                     llvm::orc::ResourceKey,
                                     llvm::orc::ResourceKey) override {}

   private:
    JITEngine::Impl* owner_;
  };

  // Lazy DefinitionGenerator wired to ManifestReader + RuntimeShims + ExternalLibraryPool
  class ManifestDefGenerator final : public llvm::orc::DefinitionGenerator {
   public:
    explicit ManifestDefGenerator(JITEngine::Impl* owner) : owner_(owner) {}

    llvm::Error tryToGenerate(
        llvm::orc::LookupState& /*LS*/,
        llvm::orc::LookupKind /*K*/,
        llvm::orc::JITDylib& JD,
        llvm::orc::JITDylibLookupFlags /*JDLookupFlags*/,
        const llvm::orc::SymbolLookupSet& LookupSet) override {
      struct PendingLazy {
        llvm::orc::SymbolStringPtr sym;
        std::string name;
        ModuleId module_id;
      };
      struct PendingAbs {
        llvm::orc::SymbolStringPtr sym;
        std::string name;
        void* addr;
      };

      std::vector<PendingLazy> pending_lazy;
      std::vector<PendingAbs> pending_abs;
      std::vector<ModuleId> mods_to_materialize;
      std::unordered_set<ModuleId> queued_mods;
      std::vector<std::string> custom_secs_needed;

      for (const auto& [sym_name_ptr, lookup_flags] : LookupSet) {
        std::string_view name(*sym_name_ptr);
        owner_->symbols_resolved_.fetch_add(1, std::memory_order_relaxed);

        // 1. Built-in RuntimeShims (emutls, dlsym/RTLD_NEXT, __cxa_atexit, __dso_handle, etc.)
        if (owner_->shims_) {
          if (auto shim_addr = owner_->shims_->lookupRuntimeShim(name)) {
            pending_abs.push_back({sym_name_ptr, std::string(name), *shim_addr});
            continue;
          }
        }

        // 2. EmulatedTLS control/template lookup (`__emutls_v.<orig>` / `__emutls_t.<orig>`)
        if (name.starts_with("__emutls_v.") || name.starts_with("__emutls_t.")) {
          std::string_view orig = name.substr(11);
          if (name.starts_with("__emutls_v.")) {
            if (void* ctrl = RuntimeShims::lookupSharedNativeTlsEmuControl(orig)) {
              pending_abs.push_back({sym_name_ptr, std::string(name), ctrl});
              continue;
            }
          }
          if (owner_->manifest_ && owner_->manifest_->isOpen()) {
            if (auto res = owner_->manifest_->lookupSymbol(orig)) {
              if (!owner_->isModuleAlreadyLoaded(res->module_id)) {
                if (queued_mods.insert(res->module_id).second) {
                  mods_to_materialize.push_back(res->module_id);
                }
                continue;
              }
              if (owner_->isSymbolClaimed(name)) {
                continue;
              }
            }
          }
        }

        // 3. Guest Manifest symbol lookup (strict guest-first!)
        if (owner_->manifest_ && owner_->manifest_->isOpen()) {
          std::string_view query_name = name;
          size_t ver_pos = query_name.find("$llvmvm_v");
          const bool is_versioned_body_lookup = (ver_pos != std::string_view::npos);
          if (is_versioned_body_lookup) {
            query_name = query_name.substr(0, ver_pos);
          }
          if (auto res = owner_->manifest_->lookupSymbol(query_name)) {
            if (!owner_->isModuleAlreadyLoaded(res->module_id)) {
              // TRUE LAZY-ON-FIRST-CALL FUNCTION STUBS (Tier 1 Chrome-scale unlock):
              // For bitcode functions AND C++ C1/D1 function GlobalAliases referenced
              // from vtables or unexecuted code paths, defer stub publication into the
              // serialized sym_claim_mu_ section below so concurrent addPreparedLinkGraph
              // and concurrent tryToGenerate calls can NEVER race with DuplicateDefinition!
              const bool is_lazy_eligible_fn =
                  res->kind == SymbolKind::Function ||
                  (res->kind == SymbolKind::Alias &&
                   (res->flags & index::kSymFlagFunction) != 0);
              const bool allow_lazy_fn_stub =
                  !is_versioned_body_lookup &&
                  is_lazy_eligible_fn &&
                  owner_->cfg_.tier_policy == TierPolicy::Tier1Only &&
                  owner_->cfg_.interpret_filter_regex.empty();
              if (allow_lazy_fn_stub) {
                auto desc_opt = owner_->manifest_->getModule(res->module_id);
                if (desc_opt &&
                    desc_opt->kind != index::ManifestModuleKind::NativeElf) {
                  pending_lazy.push_back(
                      {sym_name_ptr, std::string(name), res->module_id});
                  continue;
                }
              }

              if (queued_mods.insert(res->module_id).second) {
                mods_to_materialize.push_back(res->module_id);
              }
              continue;
            }
            // If the defining module was concurrently loaded and already claimed this
            // symbol in guest_jd_, do NOT fall through to ExternalLibraryPool!
            if (owner_->isSymbolClaimed(name)) {
              continue;
            }
          }
        }

        // 4. Custom ELF section boundaries (`__start_<sec>` / `__stop_<sec>`)
        if (name.starts_with("__start_") || name.starts_with("__stop_")) {
          std::string sec_name(name.starts_with("__start_") ? name.substr(8)
                                                            : name.substr(7));
          bool has_sec = false;
          if (owner_->manifest_ && owner_->manifest_->isOpen()) {
            auto sec_mods = owner_->manifest_->getCustomSectionModules(sec_name);
            if (!sec_mods.empty()) {
              has_sec = true;
              for (ModuleId mid : sec_mods) {
                if (!owner_->isModuleAlreadyLoaded(mid) &&
                    queued_mods.insert(mid).second) {
                  mods_to_materialize.push_back(mid);
                }
              }
            }
          }
          if (!has_sec) {
            std::lock_guard<std::mutex> lock(owner_->plugin_mu_);
            auto it = owner_->custom_sections_.find(sec_name);
            if (it != owner_->custom_sections_.end() && !it->second.plans.empty()) {
              has_sec = true;
            }
          }
          if (has_sec) {
            custom_secs_needed.push_back(sec_name);
            continue;
          }
        }

        // 5. Guest External Library Pool (RTLD_LOCAL explicit libs + libc/libm/etc.;
        //    NEVER host libLLVM-23.so!)
        if (owner_->shims_) {
          if (void* ext_addr = owner_->shims_->externalLibs().resolveSymbol(name)) {
            pending_abs.push_back({sym_name_ptr, std::string(name), ext_addr});
            continue;
          }
        }

        // 6. Weakly referenced undefined symbols (e.g. __gmon_start__, _ITM_*):
        //    Leave omitted so JITLink resolves them cleanly to nullptr (0) without
        //    polluting JITDylib in case a later module strongly defines them.
        if (lookup_flags == llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol) {
          continue;
        }
      }

      // Materialize all discovered guest modules in parallel across the compile thread pool!
      if (!mods_to_materialize.empty()) {
        if (auto err = owner_->materializeModulesBatch(mods_to_materialize); err) {
          return llvm::make_error<llvm::StringError>(
              "ManifestDefGenerator: failed to materialize module batch: " +
                  err.message,
              llvm::inconvertibleErrorCode());
        }
      }

      // Synthesize contiguous __start_<sec> / __stop_<sec> bounds if requested.
      auto lookupSetHas = [&](const llvm::orc::SymbolStringPtr& target) {
        for (const auto& kv : LookupSet) {
          if (kv.first == target) return true;
        }
        return false;
      };
      for (const auto& sec_name : custom_secs_needed) {
        auto bounds = owner_->synthesizeCustomSection(sec_name);
        if (bounds) {
          std::string start_str = "__start_" + sec_name;
          std::string stop_str = "__stop_" + sec_name;
          auto start_sym = owner_->es_->intern(start_str);
          auto stop_sym = owner_->es_->intern(stop_str);
          if (lookupSetHas(start_sym)) {
            pending_abs.push_back({start_sym, std::move(start_str), bounds->first});
          }
          if (lookupSetHas(stop_sym)) {
            pending_abs.push_back({stop_sym, std::move(stop_str), bounds->second});
          }
        }
      }

      // Atomically deduplicate against claimed_symbols_, allocate lazy stubs only for
      // still-unclaimed functions, and define into guest_jd_ while holding sym_claim_mu_
      // so concurrent addPreparedLinkGraph() / tryToGenerate() calls can never collide!
      if (!pending_lazy.empty() || !pending_abs.empty()) {
        llvm::orc::SymbolMap abs_syms;
        std::vector<std::string> newly_claimed;
        std::vector<std::string> newly_lazy;

        std::lock_guard<std::mutex> lock(owner_->sym_claim_mu_);
        for (const auto& pl : pending_lazy) {
          if (owner_->claimed_symbols_.count(pl.name)) continue;
          void* stub_addr =
              owner_->createOrGetLazyFunctionStubLocked(pl.name, pl.module_id);
          if (!stub_addr) continue;
          owner_->claimed_symbols_.insert(pl.name);
          owner_->lazy_stubbed_canonicals_.insert(pl.name);
          newly_claimed.push_back(pl.name);
          newly_lazy.push_back(pl.name);
          abs_syms[pl.sym] = llvm::orc::ExecutorSymbolDef(
              llvm::orc::ExecutorAddr::fromPtr(stub_addr),
              llvm::JITSymbolFlags::Exported);
        }

        for (const auto& pa : pending_abs) {
          if (owner_->claimed_symbols_.count(pa.name)) continue;
          owner_->claimed_symbols_.insert(pa.name);
          newly_claimed.push_back(pa.name);
          abs_syms[pa.sym] = llvm::orc::ExecutorSymbolDef(
              llvm::orc::ExecutorAddr::fromPtr(pa.addr),
              llvm::JITSymbolFlags::Exported);
        }

        if (!abs_syms.empty()) {
          if (auto err = JD.define(
                  llvm::orc::absoluteSymbols(std::move(abs_syms)))) {
            for (const auto& s : newly_claimed) {
              owner_->claimed_symbols_.erase(s);
            }
            for (const auto& s : newly_lazy) {
              owner_->lazy_stubbed_canonicals_.erase(s);
            }
            return err;
          }
        }
      }

      return llvm::Error::success();
    }

   private:
    JITEngine::Impl* owner_;
  };

  // Helper methods on Impl
  std::string resolveModulePath(const index::ModuleDescriptor& desc) const {
    std::filesystem::path p(desc.file_path);
    if (p.is_absolute() || !manifest_ || !manifest_->isOpen()) {
      return desc.file_path;
    }
    std::string_view base = manifest_->baseDir();
    if (base.empty()) return desc.file_path;
    return (std::filesystem::path(base) / p).string();
  }

  bool isModuleAlreadyLoaded(ModuleId mid) const {
    std::lock_guard<std::mutex> lock(mod_mu_);
    auto it = mod_states_.find(mid);
    return it != mod_states_.end() && it->second.state == ModLoadState::Loaded;
  }

  bool isSymbolClaimed(std::string_view name) const {
    std::lock_guard<std::mutex> lock(sym_claim_mu_);
    return claimed_symbols_.count(std::string(name)) > 0;
  }

  llvm::Expected<llvm::orc::ExecutorSymbolDef> lookupAll(
      std::string_view name) {
    return es_->lookup(
        llvm::orc::JITDylibSearchOrder{
            {guest_jd_, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
        es_->intern(name));
  }

  Result<std::unique_ptr<llvm::MemoryBuffer>> readModuleRawBytes(
      const index::ModuleDescriptor& desc) const {
    const std::string resolved_path = resolveModulePath(desc);
    if (desc.flags & index::kModFlagIsArchiveMember) {
      return ir::BitcodeLoader::readArchiveMemberBytes(
          resolved_path, desc.member_name, desc.member_offset, desc.member_size,
          /*is_thin_archive=*/(desc.flags & index::kModFlagIsThinArchive) != 0);
    }
    auto buf_or_ec = llvm::MemoryBuffer::getFile(resolved_path);
    if (!buf_or_ec) {
      return Error::make(ErrorCode::IOError,
                         "Failed to read module file '" + resolved_path +
                             "': " + buf_or_ec.getError().message());
    }
    return std::move(*buf_or_ec);
  }

  // Fast synchronous warm-cache check using manifest content_sha256_hex (zero thread churn!).
  std::optional<CompiledBitcodeObject> tryLoadCachedBitcodeFast(
      const index::ModuleDescriptor& desc) {
    if (!cache_ || !cache_->isEnabled()) return std::nullopt;
    const std::string& bc_sha = desc.content_sha256_hex;
    if (bc_sha.empty() || bc_sha.find_first_not_of('0') == std::string::npos) {
      return std::nullopt;
    }
    std::string cache_key = ObjectCache::computeKey(
        bc_sha, desc.sub_module_index, target_cpu_, cfg_.codegen_opt_level);
    if (auto hit = cache_->lookup(cache_key)) {
      cache_hits_.fetch_add(1, std::memory_order_relaxed);
      CompiledBitcodeObject out;
      out.object_buffer = std::move(hit->object_buffer);
      out.metadata = std::move(hit->metadata);
      out.rewrite.trampoline_bindings = out.metadata.trampoline_bindings;
      out.rewrite.ctors = out.metadata.ctors;
      out.from_cache = true;
      return out;
    }
    return std::nullopt;
  }

  // Thread-safe compilation of a single bitcode ModuleDescriptor (checks ObjectCache first,
  // compiles with private LLVMContext + TargetMachine on miss, stores into ObjectCache).
  Result<CompiledBitcodeObject> compileOrLoadCachedBitcode(
      const index::ModuleDescriptor& desc) {
    // 1. Fast warm-cache path if manifest recorded content_sha256_hex.
    std::string bc_sha = desc.content_sha256_hex;
    std::string cache_key;
    if (cache_ && cache_->isEnabled() && !bc_sha.empty() &&
        bc_sha.find_first_not_of('0') != std::string::npos) {
      cache_key = ObjectCache::computeKey(
          bc_sha, desc.sub_module_index, target_cpu_, cfg_.codegen_opt_level);
      if (auto hit = cache_->lookup(cache_key)) {
        cache_hits_.fetch_add(1, std::memory_order_relaxed);
        CompiledBitcodeObject out;
        out.object_buffer = std::move(hit->object_buffer);
        out.metadata = std::move(hit->metadata);
        out.rewrite.trampoline_bindings = out.metadata.trampoline_bindings;
        out.rewrite.ctors = out.metadata.ctors;
        out.from_cache = true;
        return out;
      }
    }

    // 2. Read raw bytes from disk/archive.
    auto raw_res = readModuleRawBytes(desc);
    if (!raw_res.ok()) return raw_res.error();
    auto raw_buf = std::move(raw_res.value());

    // Compute real SHA256 if manifest didn't have one (or had placeholder zeros).
    if (cache_key.empty()) {
      auto digest = llvm::SHA256::hash(llvm::ArrayRef<uint8_t>(
          reinterpret_cast<const uint8_t*>(raw_buf->getBufferStart()),
          raw_buf->getBufferSize()));
      bc_sha = llvm::toHex(digest, /*LowerCase=*/true);
      if (cache_ && cache_->isEnabled()) {
        cache_key = ObjectCache::computeKey(
            bc_sha, desc.sub_module_index, target_cpu_, cfg_.codegen_opt_level);
        if (auto hit = cache_->lookup(cache_key)) {
          cache_hits_.fetch_add(1, std::memory_order_relaxed);
          CompiledBitcodeObject out;
          out.object_buffer = std::move(hit->object_buffer);
          out.metadata = std::move(hit->metadata);
          out.rewrite.trampoline_bindings = out.metadata.trampoline_bindings;
          out.rewrite.ctors = out.metadata.ctors;
          out.from_cache = true;
          return out;
        }
      }
    }

    cache_misses_.fetch_add(1, std::memory_order_relaxed);

    // 3. Parse bitcode into a private LLVMContext.
    llvm::LLVMContext ctx;
    auto loaded_res = ir::BitcodeLoader::loadSubModuleFromMemory(
        raw_buf->getMemBufferRef(), desc.sub_module_index, ctx, desc.canonical_id);
    if (!loaded_res.ok()) return loaded_res.error();
    llvm::Module& M = *loaded_res.value().module;

    // 4. Extract rich ModuleMetadataExtract BEFORE passes mutate IR.
    hotswap::ModuleMetadataExtract meta =
        ir::extractModuleMetadata(M, desc.canonical_id, bc_sha);

    // 5. Run preparation passes: LowerLTOIntrinsics -> TLSModel -> HotswapRewrite.
    if (auto err = ir::runLowerLTOIntrinsicsPass(M); err) return err;
    if (auto err = ir::runTLSModelPass(M, native_elf_tls_symbols_); err) return err;

    ir::HotswapPassOptions hopts;
    hopts.module_id = desc.canonical_id;
    hopts.generation = 1;
    hopts.rewrite_calls_through_trampolines = true;
    auto rewrite_res = ir::runHotswapRewritePass(M, hopts);
    if (!rewrite_res.ok()) return rewrite_res.error();

    meta.trampoline_bindings = rewrite_res.value().trampoline_bindings;
    meta.ctors = rewrite_res.value().ctors;

    // 6. Emit address-independent PIC ELF .o using private TargetMachine.
    auto obj_res = emitObjectFromModule(M, target_triple_, target_cpu_,
                                        cfg_.codegen_opt_level,
                                        /*use_emulated_tls=*/true);
    if (!obj_res.ok()) return obj_res.error();

    // 7. Store into persistent lock-free ObjectCache (.meta + .o).
    if (cache_ && cache_->isEnabled() && !cache_key.empty()) {
      (void)cache_->store(cache_key, obj_res.value()->getBufferStart(),
                          obj_res.value()->getBufferSize(), meta);
    }

    CompiledBitcodeObject out;
    out.object_buffer = std::move(obj_res.value());
    out.metadata = std::move(meta);
    out.rewrite = std::move(rewrite_res.value());
    out.from_cache = false;
    return out;
  }

  // Deduplicates weak/losing symbols in a LinkGraph against manifest & already-defined symbols,
  // injects canonical TrampolineTable absolute symbols so looking up `Canon` triggers emission
  // of `G` and auto-wires `Canon$llvmvm_v1` in PostFixupPasses, and submits to ObjectLinkingLayer.
  // Normalize ELF object (unifies duplicate SHF_ALLOC section permissions like Chromium's
  // `protected_memory` R-- vs RW-, and converts SHT_CREL -> SHT_RELA if present).
  Error addPreparedLinkGraph(
      ModuleId module_id,
      const std::string& canonical_mod_id,
      std::unique_ptr<llvm::MemoryBuffer> obj_buf,
      bool is_native_elf,
      const std::vector<std::pair<std::string, std::string>>& trampoline_bindings,
      const hotswap::ModuleMetadataExtract* metadata_opt,
      llvm::orc::ResourceTrackerSP rt) {
    auto norm_res =
        ir::BitcodeLoader::normalizeNativeElfObject(obj_buf->getMemBufferRef());
    if (!norm_res.ok()) return norm_res.error();
    obj_buf = std::move(norm_res.value());

    // Parse LinkGraph from ELF .o buffer.
    const std::string graph_name =
        canonical_mod_id + "#g1#" +
        std::to_string(graph_seq_.fetch_add(1, std::memory_order_relaxed));
    auto buf_ref = llvm::MemoryBufferRef(obj_buf->getBuffer(), graph_name);
    auto graph_or_err = llvm::jitlink::createLinkGraphFromObject(
        buf_ref, es_->getSymbolStringPool());
    if (!graph_or_err) {
      return Error::make(ErrorCode::LinkError,
                         "createLinkGraphFromObject failed for '" +
                             canonical_mod_id + "': " +
                             llvmErrToString(graph_or_err.takeError()));
    }
    std::unique_ptr<llvm::jitlink::LinkGraph> G = std::move(*graph_or_err);

    // Map body_name -> list of canonical names (multiple when C++ C1/D1 or C aliases
    // share the same versioned body!).
    std::unordered_map<std::string, std::vector<std::string>> body_to_canons;
    for (const auto& [canon, body] : trampoline_bindings) {
      body_to_canons[body].push_back(canon);
    }

    // Index existing external symbols in G by name for O(1) lookup.
    std::unordered_map<std::string_view, llvm::jitlink::Symbol*> ext_by_name;
    for (auto* Sym : G->external_symbols()) {
      if (Sym->hasName() && !(*Sym->getName()).empty()) {
        ext_by_name[*Sym->getName()] = Sym;
      }
    }

    // Register module metadata in MetadataStore before acquiring sym_claim_mu_.
    if (metadata_ && metadata_opt) {
      metadata_->registerModule(*metadata_opt);
    }

    // Pre-plan non-standard custom sections (e.g. `mysec`, `protected_memory`) BEFORE
    // adding G to ObjectLinkingLayer:
    // - Mark all blocks/symbols in custom sections live so dead-stripping never drops them.
    // - Record exact section size/align + a synthetic trigger symbol so synthesizeCustomSection
    //   can allocate a single contiguous [__start_<sec>, __stop_<sec>) buffer without deadlock!
    {
      for (auto& Sec : G->sections()) {
        if (isStandardElfSection(Sec.getName())) continue;
        size_t sec_size = 0;
        size_t max_align = 1;
        for (auto* B : Sec.blocks()) {
          size_t ba = std::max<size_t>(1, static_cast<size_t>(B->getAlignment()));
          max_align = std::max(max_align, ba);
          sec_size = llvm::alignTo(sec_size, ba);
          sec_size += B->getSize();
        }
        if (sec_size == 0) continue;

        bool any_sym_in_sec = false;
        for (auto* S : Sec.symbols()) {
          S->setLive(true);
          any_sym_in_sec = true;
        }
        if (!any_sym_in_sec) {
          for (auto* B : Sec.blocks()) {
            G->addAnonymousSymbol(*B, 0, B->getSize(), false, /*IsLive=*/true);
          }
        }

        std::string sec_name = Sec.getName().str();
        std::string trig = "__llvmvm_csec_" + sec_name + "_" +
                           std::to_string(graph_seq_.fetch_add(1, std::memory_order_relaxed));
        G->addAbsoluteSymbol(G->intern(trig), llvm::orc::ExecutorAddr(1), 0,
                             llvm::jitlink::Linkage::Strong,
                             llvm::jitlink::Scope::Default, /*IsLive=*/true);

        std::lock_guard<std::mutex> lock(plugin_mu_);
        auto& cstate = custom_sections_[sec_name];
        CustomSectionModPlan plan;
        plan.module_id = module_id;
        plan.graph_name = graph_name;
        plan.trigger_sym = std::move(trig);
        plan.size = sec_size;
        plan.align = max_align;
        cstate.plans.push_back(std::move(plan));
      }
    }

    // For native ELF .o modules that contain .init_array*, add a synthetic trigger symbol
    // so materializeConstructors() can force JITLink emission and extract relocated ctor ptrs.
    if (is_native_elf && module_id != kInvalidModuleId) {
      bool has_init_array = false;
      for (auto& Sec : G->sections()) {
        uint32_t prio = 0;
        if (parseInitArrayPriority(Sec.getName(), &prio)) {
          has_init_array = true;
          for (auto* B : Sec.blocks()) {
            for (auto* S : Sec.symbols()) {
              if (&S->getBlock() == B) S->setLive(true);
            }
          }
        }
      }
      if (has_init_array) {
        std::string trig = "__llvmvm_native_init_mod_" + std::to_string(module_id);
        G->addAbsoluteSymbol(G->intern(trig), llvm::orc::ExecutorAddr(1), 0,
                             llvm::jitlink::Linkage::Strong,
                             llvm::jitlink::Scope::Default, /*IsLive=*/true);
      }
    }

    std::vector<std::pair<std::string, std::string>> active_bindings;
    std::vector<llvm::jitlink::Symbol*> defined_snapshot(
        G->defined_symbols().begin(), G->defined_symbols().end());

    // Hold sym_claim_mu_ continuously across symbol deduplication, canonical trampoline
    // binding, GraphLinkContext registration, AND obj_layer_->add(rt, G) so concurrent
    // ManifestDefGenerator::tryToGenerate() and addPreparedLinkGraph() calls can NEVER
    // race with DuplicateDefinition!
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      std::unordered_set<std::string> won_bodies;
      std::vector<std::string> newly_claimed;

      // 1. Deduplicate defined symbols (handling COMDAT / linkonce_odr / weak collisions)
      //    and promote Scope::Hidden -> Scope::Default on all winning cross-TU symbols
      //    (Chromium builds with -fvisibility=hidden; all guest TUs share guest_jd_).
      for (auto* Sym : defined_snapshot) {
        if (!Sym->hasName() || (*Sym->getName()).empty() ||
            Sym->getScope() == llvm::jitlink::Scope::Local) {
          continue;
        }
        std::string sname((*Sym->getName()).data(), (*Sym->getName()).size());

        // Check if this is a versioned function body (`<canon>$llvmvm_v1`).
        auto b_it = body_to_canons.find(sname);
        if (b_it != body_to_canons.end()) {
          const auto& canons = b_it->second;
          bool loses_to_manifest = false;
          if (manifest_ && manifest_->isOpen() &&
              module_id != kInvalidModuleId &&
              Sym->getLinkage() == llvm::jitlink::Linkage::Weak) {
            bool owns_any = false;
            bool found_any = false;
            for (const auto& canon : canons) {
              if (auto mres = manifest_->lookupSymbol(canon)) {
                found_any = true;
                if (mres->module_id == module_id) {
                  owns_any = true;
                  break;
                }
              }
            }
            if (found_any && !owns_any) loses_to_manifest = true;
          }
          // Check if the primary canonical (or all canonicals) was already claimed
          // without a lazy stub (e.g. a RuntimeShim like malloc/localtime or an earlier winner).
          bool all_canons_nonlazy_claimed = !canons.empty();
          for (const auto& canon : canons) {
            const bool has_lazy_stub = lazy_stubbed_canonicals_.count(canon) > 0;
            if (has_lazy_stub || !claimed_symbols_.count(canon)) {
              all_canons_nonlazy_claimed = false;
              break;
            }
          }
          if (loses_to_manifest || claimed_symbols_.count(sname) ||
              all_canons_nonlazy_claimed) {
            // Losing weak/linkonce_odr copy: keep internal to avoid duplicate definition.
            Sym->setScope(llvm::jitlink::Scope::Local);
            continue;
          }
          claimed_symbols_.insert(sname);
          newly_claimed.push_back(sname);
          won_bodies.insert(sname);
          if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
            Sym->setScope(llvm::jitlink::Scope::Default);
          }
          // Mark live so JITLink dead-stripping never drops the function body!
          Sym->setLive(true);
          continue;
        }

        // Keep DWARF personality indirection pointers (e.g. DW.ref.__gxx_personality_v0)
        // local to each LinkGraph so modules never cross-couple .eh_frame CIE pointers.
        if (sname.starts_with("DW.ref.")) {
          Sym->setScope(llvm::jitlink::Scope::Local);
          continue;
        }

        // Handle `module asm ".globl foo"` functions inside bitcode modules that were
        // previously given a lazy function stub (no `foo$llvmvm_v1` was emitted by
        // HotswapRewritePass): rename the defined symbol to `foo$llvmvm_v1` so it never
        // collides with guest_jd_'s `foo -> StubAddr`, and upgrade the lazy slot in PostFixup!
        if (lazy_stubbed_canonicals_.count(sname)) {
          std::string body = makeVersionedBodyName(sname, 1);
          if (!claimed_symbols_.count(body)) {
            Sym->setName(G->intern(body));
            Sym->setScope(llvm::jitlink::Scope::Default);
            Sym->setLive(true);
            claimed_symbols_.insert(body);
            newly_claimed.push_back(body);
            won_bodies.insert(body);
            canon_to_body_sym_[sname] = body;
            active_bindings.emplace_back(sname, body);
            continue;
          }
          Sym->setScope(llvm::jitlink::Scope::Local);
          continue;
        }

        // Non-versioned symbol (globals, _ZTV*, _ZTI*, _ZTS*, __emutls_v.*, native ELF funcs).
        bool loses_to_manifest = false;
        if (manifest_ && manifest_->isOpen() && module_id != kInvalidModuleId &&
            Sym->getLinkage() == llvm::jitlink::Linkage::Weak) {
          std::string_view mquery = sname;
          if (mquery.starts_with("__emutls_v.") || mquery.starts_with("__emutls_t.")) {
            mquery = mquery.substr(11);
          }
          if (auto mres = manifest_->lookupSymbol(mquery)) {
            if (mres->module_id != module_id) loses_to_manifest = true;
          }
        }
        if (loses_to_manifest || claimed_symbols_.count(sname)) {
          // Redirect all references inside G to the already-winning external symbol!
          if (!ext_by_name.count(sname)) {
            G->makeExternal(*Sym);
            ext_by_name[*Sym->getName()] = Sym;
          } else {
            Sym->setScope(llvm::jitlink::Scope::Local);
          }
          continue;
        }
        claimed_symbols_.insert(sname);
        newly_claimed.push_back(sname);
        if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
          Sym->setScope(llvm::jitlink::Scope::Default);
        }
      }

      // 2. Bind canonical trampoline stubs ONLY for bodies THIS graph won!
      for (const auto& [canon, body] : trampoline_bindings) {
        if (!won_bodies.count(body)) {
          // Cross-TU alias support (e.g. TU 1 won C2$llvmvm_v1, TU 2 defines alias C1 -> C2):
          // record canon -> body so any lazy stub for C1 resolves to TU 1's winning body!
          if (claimed_symbols_.count(body)) {
            canon_to_body_sym_.emplace(canon, body);
          }
          continue;
        }
        canon_to_body_sym_[canon] = body;

        // If `canon` was ALREADY published into guest_jd_ as a lazy function stub,
        // do NOT re-export `canon` in G (would cause DuplicateDefinition!). Instead bind
        // any intra-G external ref locally to StubAddr and add (canon, body) to
        // active_bindings so PostFixupPasses upgrades the lazy slot via casTarget().
        if (lazy_stubbed_canonicals_.count(canon)) {
          auto slot_opt = trampolines_->lookupSlot(canon);
          if (!slot_opt) continue;
          void* stub_addr = trampolines_->getStubAddr(*slot_opt);
          active_bindings.emplace_back(canon, body);

          auto eit = ext_by_name.find(canon);
          if (eit != ext_by_name.end()) {
            // makeAbsolute sets Scope::Local — keeping it Local avoids exporting a dup!
            G->makeAbsolute(*eit->second,
                            llvm::orc::ExecutorAddr::fromPtr(stub_addr));
            ext_by_name.erase(eit);
          }
          continue;
        }

        if (claimed_symbols_.count(canon)) continue;

        // NEVER leave a TrampolineTable slot initialized to nullptr! Always arm it with
        // its 16B lazy-compile stub before publishing StubAddr into G so any concurrent
        // call arriving before notifyEmitted(G) finishes patching all slots cleanly
        // enters resolveLazySlot() instead of jumping to ip = 0x0!
        void* stub_addr = createOrGetLazyFunctionStubLocked(
            canon, module_id, canonical_mod_id);
        if (!stub_addr) {
          auto slot_res = trampolines_->getOrCreateSlot(canon, nullptr);
          if (!slot_res.ok()) {
            for (const auto& s : newly_claimed) claimed_symbols_.erase(s);
            return slot_res.error();
          }
          stub_addr = trampolines_->getStubAddr(slot_res.value());
        }
        claimed_symbols_.insert(canon);
        newly_claimed.push_back(canon);
        active_bindings.emplace_back(canon, body);

        auto eit = ext_by_name.find(canon);
        if (eit != ext_by_name.end()) {
          // Convert existing external symbol in G to an exported absolute symbol pointing
          // to StubAddr (note LinkGraph::makeAbsolute sets Scope::Local, so restore Default!).
          llvm::jitlink::Symbol* sym = eit->second;
          G->makeAbsolute(*sym, llvm::orc::ExecutorAddr::fromPtr(stub_addr));
          sym->setScope(llvm::jitlink::Scope::Default);
          sym->setLinkage(llvm::jitlink::Linkage::Strong);
          sym->setLive(true);
          ext_by_name.erase(eit);
        } else {
          G->addAbsoluteSymbol(G->intern(canon),
                               llvm::orc::ExecutorAddr::fromPtr(stub_addr), 0,
                               llvm::jitlink::Linkage::Strong,
                               llvm::jitlink::Scope::Default, /*IsLive=*/true);
        }
      }

      // Attach GraphLinkContext keeping obj_buf alive until JITLink finishes emitting G.
      auto ctx = std::make_shared<GraphLinkContext>();
      ctx->backing_buffer = std::move(obj_buf);
      ctx->graph_name = graph_name;
      ctx->module_id = canonical_mod_id;
      ctx->manifest_module_id = module_id;
      ctx->generation = 1;
      ctx->is_native_elf = is_native_elf;
      ctx->trampoline_bindings = std::move(active_bindings);
      {
        std::lock_guard<std::mutex> plock(plugin_mu_);
        pending_graph_ctxs_[graph_name] = ctx;
      }

      if (auto err = obj_layer_->add(std::move(rt), std::move(G))) {
        {
          std::lock_guard<std::mutex> plock(plugin_mu_);
          pending_graph_ctxs_.erase(graph_name);
        }
        for (const auto& s : newly_claimed) claimed_symbols_.erase(s);
        return Error::make(ErrorCode::LinkError,
                           "ObjectLinkingLayer::add failed for '" +
                               canonical_mod_id + "': " +
                               llvmErrToString(std::move(err)));
      }
    }

    return Error::success();
  }

  // Allocates (or reuses) a TrampolineTable slot pointing to its 16B lazy-compile stub
  // WITHOUT compiling or materializing `module_id` yet.
  // Caller MUST hold `sym_claim_mu_`.
  void* createOrGetLazyFunctionStubLocked(
      std::string_view canonical_name,
      ModuleId module_id,
      std::string_view canonical_mod_id = {}) {
    auto slot_res = trampolines_->getOrCreateSlot(canonical_name, nullptr);
    if (!slot_res.ok()) return nullptr;
    SlotId slot = slot_res.value();
    void* lazy_stub = trampolines_->getOrCreateLazyStub(slot);
    if (!lazy_stub) return nullptr;
    void* stub_addr = trampolines_->getStubAddr(slot);

    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      auto& entry = lazy_slots_[slot];
      if (entry.canonical_name.empty()) {
        entry.canonical_name = std::string(canonical_name);
        entry.module_id = module_id;
        entry.lazy_stub_addr = lazy_stub;
      }
      if (entry.canonical_mod_id.empty() && !canonical_mod_id.empty()) {
        entry.canonical_mod_id = std::string(canonical_mod_id);
      }
    }
    return stub_addr;
  }

  // Invoked by `__llvmvm_lazy_resolve_asm` on the very first call to a lazy-stubbed function.
  // Thread-safe & hotswap-safe: serializes per-module compilation, links the module once
  // to SymbolState::Ready (ensuring all transitive vtables/globals/code are finalized!),
  // upgrades its TrampolineTable slots via casTarget, and tail-jumps to the live target.
  void* resolveLazySlot(SlotId slot_id) {
    // Fast path: another thread (or a live hotswap!) already resolved this slot.
    void* cur = trampolines_->getTarget(slot_id);
    if (cur != nullptr && !trampolines_->isLazyStub(cur)) {
      return cur;
    }

    ForkReadGuard fork_guard(fork_mu_);
    // Re-check after acquiring fork read guard in case another thread finished.
    cur = trampolines_->getTarget(slot_id);
    if (cur != nullptr && !trampolines_->isLazyStub(cur)) {
      return cur;
    }

    LazySlotInfo info;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      auto it = lazy_slots_.find(slot_id);
      if (it == lazy_slots_.end()) {
        std::cerr << "[llvmvm:lazy] FATAL: unknown lazy slot " << slot_id << "\n";
        std::abort();
      }
      info = it->second;
    }

    if (info.module_id != kInvalidModuleId) {
      if (auto err = materializeModule(info.module_id); err) {
        std::cerr << "[llvmvm:lazy] FATAL: failed to materialize module "
                  << info.module_id << " for '" << info.canonical_name
                  << "': " << err.message << "\n";
        std::abort();
      }
    }

    std::string body_sym;
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      auto it = canon_to_body_sym_.find(info.canonical_name);
      if (it != canon_to_body_sym_.end()) {
        body_sym = it->second;
      } else {
        body_sym = makeVersionedBodyName(info.canonical_name, 1);
      }
    }

    auto sym_or_err = lookupAll(body_sym);
    drainPendingCustomSectionTriggers();

    if (!sym_or_err) {
      std::string err_msg = llvmErrToString(sym_or_err.takeError());
      // Check if a concurrent thread or live hotswap already resolved the slot!
      void* now = trampolines_->getTarget(slot_id);
      if (now != nullptr && !trampolines_->isLazyStub(now)) {
        return now;
      }
      // Fallback: check external library pool (e.g. weak alias overridden externally).
      if (shims_) {
        if (void* ext = shims_->externalLibs().resolveSymbol(info.canonical_name)) {
          trampolines_->casTarget(slot_id, info.lazy_stub_addr, ext);
          void* live = trampolines_->getTarget(slot_id);
          return live ? live : ext;
        }
      }
      std::cerr << "[llvmvm:lazy] FATAL: failed to link lazy function '"
                << info.canonical_name << "' (body '" << body_sym
                << "', module " << info.module_id << "): " << err_msg << "\n";
      std::abort();
    }

    // `lookupAll(body_sym)` returned SymbolState::Ready for THIS specific body symbol:
    // ONLY upgrade `slot_id` itself (never sibling functions in the same LinkGraph, which
    // have independent per-block SymbolDependenceGroups in LLVM 23!).
    void* body_addr = sym_or_err->getAddress().toPtr<void*>();
    void* target = trampolines_->getTarget(slot_id);
    if (target == nullptr || trampolines_->isLazyStub(target)) {
      void* desired = body_addr;
      if (tier0_provider_) {
        std::string mod_canon = info.canonical_mod_id;
        if (mod_canon.empty() && manifest_ &&
            info.module_id != kInvalidModuleId) {
          if (auto desc_opt = manifest_->getModule(info.module_id)) {
            mod_canon = desc_opt->canonical_id;
          }
        }
        if (!mod_canon.empty()) {
          if (void* t0 = tier0_provider_(info.canonical_name, mod_canon)) {
            desired = t0;
          }
        }
      }
      trampolines_->casTarget(slot_id, target, desired);
      target = trampolines_->getTarget(slot_id);
      if (!target || trampolines_->isLazyStub(target)) target = desired;
    }
    return target;
  }

  // Parallel batch materialization for multiple modules (used by both materializeConstructors
  // and ManifestDefGenerator::tryToGenerate for data/vtable batches).
  Error materializeModulesBatch(const std::vector<ModuleId>& mods) {
    if (mods.empty()) return Error::success();
    if (mods.size() == 1) return materializeModule(mods[0]);
    if (!manifest_ || !manifest_->isOpen()) {
      return Error::make(ErrorCode::InvalidArgument,
                         "materializeModulesBatch: no open manifest");
    }

    std::vector<ModuleId> claimed_bitcode;
    std::vector<ModuleId> native_or_wait;
    std::unordered_set<ModuleId> seen;

    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (ModuleId mid : mods) {
        if (!seen.insert(mid).second) continue;
        auto& st = mod_states_[mid];
        if (st.state == ModLoadState::Loaded) continue;
        if (st.state == ModLoadState::Failed) return st.last_error;
        if (st.state == ModLoadState::Loading) {
          if (st.loading_tid != std::this_thread::get_id()) {
            native_or_wait.push_back(mid);
          }
          continue;
        }
        auto desc_opt = manifest_->getModule(mid);
        if (!desc_opt) {
          return Error::make(ErrorCode::NotFound,
                             "ModuleId " + std::to_string(mid) +
                                 " not found in manifest");
        }
        if (desc_opt->kind == index::ManifestModuleKind::NativeElf) {
          native_or_wait.push_back(mid);
        } else {
          st.state = ModLoadState::Loading;
          st.loading_tid = std::this_thread::get_id();
          claimed_bitcode.push_back(mid);
        }
      }
    }

    // Load warm ObjectCache hits synchronously (avoiding thousands of short-lived OS
    // threads on warm cache!), and only fan out genuine cold cache misses across threads!
    if (!claimed_bitcode.empty()) {
      std::vector<std::optional<CompiledBitcodeObject>> compiled(
          claimed_bitcode.size());
      std::vector<Error> compile_errs(claimed_bitcode.size(), Error::success());
      std::vector<size_t> cold_indices;
      cold_indices.reserve(claimed_bitcode.size());

      for (size_t i = 0; i < claimed_bitcode.size(); ++i) {
        auto desc_opt = manifest_->getModule(claimed_bitcode[i]);
        if (!desc_opt) {
          compile_errs[i] =
              Error::make(ErrorCode::NotFound, "ModuleId missing in manifest");
          continue;
        }
        if (auto hit = tryLoadCachedBitcodeFast(*desc_opt)) {
          compiled[i] = std::move(*hit);
        } else {
          cold_indices.push_back(i);
        }
      }

      if (!cold_indices.empty()) {
        uint32_t num_threads = cfg_.compile_threads;
        if (num_threads == 0) {
          unsigned hw = std::thread::hardware_concurrency();
          num_threads = std::min<uint32_t>(32, hw ? hw : 4);
        }
        num_threads = std::min<uint32_t>(
            num_threads, static_cast<uint32_t>(cold_indices.size()));
        num_threads = std::max<uint32_t>(1, num_threads);

        std::atomic<size_t> next_cold{0};
        auto worker = [&]() {
          while (true) {
            size_t c = next_cold.fetch_add(1, std::memory_order_relaxed);
            if (c >= cold_indices.size()) break;
            size_t idx = cold_indices[c];
            ModuleId mid = claimed_bitcode[idx];
            auto desc_opt = manifest_->getModule(mid);
            if (!desc_opt) {
              compile_errs[idx] = Error::make(ErrorCode::NotFound,
                                              "ModuleId missing in manifest");
              continue;
            }
            auto comp_res = compileOrLoadCachedBitcode(*desc_opt);
            if (!comp_res.ok()) {
              compile_errs[idx] = comp_res.error();
            } else {
              compiled[idx] = std::move(comp_res.value());
            }
          }
        };

        if (num_threads > 1 && cold_indices.size() >= 2) {
          std::vector<std::thread> threads;
          threads.reserve(num_threads);
          for (uint32_t t = 0; t < num_threads; ++t) threads.emplace_back(worker);
          for (auto& th : threads) th.join();
        } else {
          worker();
        }
      }

      auto default_rt = guest_jd_->getDefaultResourceTracker();
      Error first_err = Error::success();
      for (size_t i = 0; i < claimed_bitcode.size(); ++i) {
        ModuleId mid = claimed_bitcode[i];
        Error mod_err = compile_errs[i];
        std::vector<std::pair<uint32_t, std::string>> ctors;
        if (!mod_err && compiled[i]) {
          auto desc_opt = manifest_->getModule(mid);
          auto& comp = *compiled[i];
          ctors = comp.rewrite.ctors;
          mod_err = addPreparedLinkGraph(
              mid, desc_opt->canonical_id, std::move(comp.object_buffer),
              /*is_native_elf=*/false, comp.rewrite.trampoline_bindings,
              &comp.metadata, default_rt);
          if (!mod_err) {
            bitcode_modules_loaded_.fetch_add(1, std::memory_order_relaxed);
          }
        }
        {
          std::lock_guard<std::mutex> lock(mod_mu_);
          auto& st = mod_states_[mid];
          if (mod_err) {
            st.state = ModLoadState::Failed;
            st.last_error = mod_err;
            if (!first_err) first_err = mod_err;
          } else {
            st.state = ModLoadState::Loaded;
            st.bitcode_ctors = std::move(ctors);
          }
        }
      }
      mod_cv_.notify_all();
      if (first_err) return first_err;
    }

    // Materialize native ELF modules or wait for modules concurrently loaded by other threads.
    for (ModuleId mid : native_or_wait) {
      if (auto err = materializeModule(mid); err) return err;
    }
    return Error::success();
  }

  Error materializeModule(ModuleId module_id) {
    if (!manifest_ || !manifest_->isOpen()) {
      return Error::make(ErrorCode::InvalidArgument,
                         "materializeModule: no open manifest");
    }

    // Per-module once-guard preventing duplicate concurrent loads without global deadlock.
    {
      std::unique_lock<std::mutex> lock(mod_mu_);
      auto& st = mod_states_[module_id];
      while (st.state == ModLoadState::Loading) {
        if (st.loading_tid == std::this_thread::get_id()) {
          return Error::success();
        }
        mod_cv_.wait(lock);
      }
      if (st.state == ModLoadState::Loaded) return Error::success();
      if (st.state == ModLoadState::Failed) return st.last_error;
      st.state = ModLoadState::Loading;
      st.loading_tid = std::this_thread::get_id();
    }

    auto finishState = [&](Error err,
                           std::vector<std::pair<uint32_t, std::string>> ctors = {}) {
      std::lock_guard<std::mutex> lock(mod_mu_);
      auto& st = mod_states_[module_id];
      if (err) {
        st.state = ModLoadState::Failed;
        st.last_error = err;
      } else {
        st.state = ModLoadState::Loaded;
        st.bitcode_ctors = std::move(ctors);
      }
      mod_cv_.notify_all();
      return err;
    };

    auto desc_opt = manifest_->getModule(module_id);
    if (!desc_opt) {
      return finishState(Error::make(ErrorCode::NotFound,
                                     "ModuleId " + std::to_string(module_id) +
                                         " not found in manifest"));
    }
    const auto& desc = *desc_opt;
    auto rt = guest_jd_->getDefaultResourceTracker();

    if (desc.kind == index::ManifestModuleKind::NativeElf) {
      auto raw_res = readModuleRawBytes(desc);
      if (!raw_res.ok()) return finishState(raw_res.error());

      // CRITICAL Chromium fix: convert SHT_CREL -> SHT_RELA before JITLink!
      auto norm_res = ir::BitcodeLoader::normalizeNativeElfObject(
          raw_res.value()->getMemBufferRef());
      if (!norm_res.ok()) return finishState(norm_res.error());

      if (auto err = addPreparedLinkGraph(module_id, desc.canonical_id,
                                          std::move(norm_res.value()),
                                          /*is_native_elf=*/true, {}, nullptr, rt);
          err) {
        return finishState(err);
      }
      native_elf_modules_loaded_.fetch_add(1, std::memory_order_relaxed);
      return finishState(Error::success());
    }

    // Bitcode or EmbeddedBitcode module.
    auto comp_res = compileOrLoadCachedBitcode(desc);
    if (!comp_res.ok()) return finishState(comp_res.error());

    auto& comp = comp_res.value();
    auto ctors = comp.rewrite.ctors;
    if (auto err = addPreparedLinkGraph(
            module_id, desc.canonical_id, std::move(comp.object_buffer),
            /*is_native_elf=*/false, comp.rewrite.trampoline_bindings,
            &comp.metadata, rt);
        err) {
      return finishState(err);
    }

    bitcode_modules_loaded_.fetch_add(1, std::memory_order_relaxed);
    return finishState(Error::success(), std::move(ctors));
  }

  std::optional<std::pair<void*, void*>> synthesizeCustomSection(
      const std::string& sec_name) {
    if (shims_) {
      auto s = shims_->lookupRuntimeShim("__start_" + sec_name);
      auto e = shims_->lookupRuntimeShim("__stop_" + sec_name);
      if (s && e) return std::make_pair(*s, *e);
    }

    // Materialize all defining modules (only adds LinkGraphs — zero blocking ES->lookup,
    // so 100% deadlock-free even when the currently-linking module itself defines `sec_name`!).
    if (manifest_ && manifest_->isOpen()) {
      for (ModuleId mid : manifest_->getCustomSectionModules(sec_name)) {
        (void)materializeModule(mid);
      }
    }

    void* start_ptr = nullptr;
    void* stop_ptr = nullptr;
    std::vector<std::string> triggers_to_queue;

    {
      std::lock_guard<std::mutex> lock(plugin_mu_);
      auto it = custom_sections_.find(sec_name);
      if (it == custom_sections_.end() || it->second.plans.empty()) {
        return std::nullopt;
      }
      auto& cstate = it->second;
      if (!cstate.allocated) {
        std::stable_sort(
            cstate.plans.begin(), cstate.plans.end(),
            [](const CustomSectionModPlan& a, const CustomSectionModPlan& b) {
              return a.module_id < b.module_id;
            });

        size_t total_size = 0;
        for (auto& plan : cstate.plans) {
          total_size = llvm::alignTo(total_size, std::max<size_t>(1, plan.align));
          plan.assigned_offset = total_size;
          total_size += plan.size;
        }

        auto page_res =
            arena_->allocateJitPages(std::max<size_t>(total_size, 1), 4096);
        if (!page_res.ok()) return std::nullopt;

        auto* dst = static_cast<uint8_t*>(page_res.value());
        std::memset(dst, 0, total_size);
        cstate.start_ptr = dst;
        cstate.stop_ptr = dst + total_size;
        cstate.allocated = true;

        // Copy any stashed bytes from modules that already emitted earlier, and queue
        // trigger symbols for not-yet-emitted defining modules so lookupCanonical drains them!
        for (auto& plan : cstate.plans) {
          if (!plan.stashed_bytes.empty()) {
            size_t n = std::min(plan.stashed_bytes.size(), plan.size);
            std::memcpy(dst + plan.assigned_offset, plan.stashed_bytes.data(), n);
            plan.stashed_bytes.clear();
            plan.copied = true;
          } else if (!plan.copied && !plan.trigger_sym.empty()) {
            triggers_to_queue.push_back(plan.trigger_sym);
          }
        }
      }
      start_ptr = cstate.start_ptr;
      stop_ptr = cstate.stop_ptr;
    }

    if (!triggers_to_queue.empty()) {
      std::lock_guard<std::mutex> tlock(custom_sec_trigger_mu_);
      pending_custom_sec_triggers_.insert(pending_custom_sec_triggers_.end(),
                                          triggers_to_queue.begin(),
                                          triggers_to_queue.end());
    }

    if (shims_) {
      shims_->registerCustomSectionBounds(sec_name, start_ptr, stop_ptr);
    }
    return std::make_pair(start_ptr, stop_ptr);
  }

  // Safely emits any queued custom-section defining modules OUTSIDE DefinitionGenerator
  // callbacks so all cross-module entries are relocated & copied into [__start_, __stop_).
  void drainPendingCustomSectionTriggers() {
    while (true) {
      std::vector<std::string> batch;
      {
        std::lock_guard<std::mutex> lock(custom_sec_trigger_mu_);
        if (pending_custom_sec_triggers_.empty()) break;
        batch = std::move(pending_custom_sec_triggers_);
        pending_custom_sec_triggers_.clear();
      }
      for (const auto& trig : batch) {
        auto r = lookupAll(trig);
        if (!r) llvm::consumeError(r.takeError());
      }
    }
  }

  // Configuration & collaborators
  VMConfig cfg_;
  VMArena* arena_ = nullptr;
  const index::ManifestReader* manifest_ = nullptr;
  hotswap::TrampolineTable* trampolines_ = nullptr;
  hotswap::MetadataStore* metadata_ = nullptr;
  ObjectCache* cache_ = nullptr;
  RuntimeShims* shims_ = nullptr;
  Tier0ClosureProvider tier0_provider_;

  std::string target_triple_;
  std::string target_cpu_;
  std::unordered_set<std::string> native_elf_tls_symbols_;

  // ORC JIT core
  std::unique_ptr<llvm::orc::ExecutionSession> es_;
  VMArenaJITLinkMemoryManager* mem_mgr_ = nullptr;
  std::unique_ptr<llvm::orc::ObjectLinkingLayer> obj_layer_;
  llvm::orc::JITDylib* guest_jd_ = nullptr;
  std::shared_ptr<LLVMVMPlugin> plugin_;

  // Reentrant read-lock guard backed by pthread_rwlock_t so multiple threads compile/resolve
  // concurrently while pthread_atfork's exclusive wrlock waits for all in-flight ORC/JIT work
  // to finish before fork(), and unlockAfterForkChild() safely re-initializes the rwlock
  // (glibc pthread_rwlock_unlock fails if child_tid != parent_tid!).
  struct ForkReadGuard {
    pthread_rwlock_t* rw = nullptr;
    bool locked = false;
    explicit ForkReadGuard(pthread_rwlock_t& r) : rw(&r) {
      if (tlsDepth()++ == 0) {
        pthread_rwlock_rdlock(rw);
        locked = true;
      }
    }
    ~ForkReadGuard() {
      if (--tlsDepth() == 0 && locked) {
        pthread_rwlock_unlock(rw);
      }
    }
    ForkReadGuard(const ForkReadGuard&) = delete;
    ForkReadGuard& operator=(const ForkReadGuard&) = delete;
    static int& tlsDepth() {
      thread_local int depth = 0;
      return depth;
    }
  };

  // Synchronization & tracking
  pthread_rwlock_t fork_mu_ = PTHREAD_RWLOCK_INITIALIZER;
  mutable std::mutex mod_mu_;
  std::condition_variable mod_cv_;
  std::unordered_map<ModuleId, ModuleSlotState> mod_states_;

  struct LazySlotInfo {
    std::string canonical_name;
    std::string canonical_mod_id;
    ModuleId module_id = kInvalidModuleId;
    void* lazy_stub_addr = nullptr;
  };

  std::mutex lazy_mu_;
  std::unordered_map<SlotId, LazySlotInfo> lazy_slots_;

  mutable std::mutex sym_claim_mu_;
  std::unordered_set<std::string> claimed_symbols_;
  std::unordered_set<std::string> lazy_stubbed_canonicals_;
  std::unordered_map<std::string, std::string> canon_to_body_sym_;

  std::mutex plugin_mu_;
  std::unordered_map<std::string, std::shared_ptr<GraphLinkContext>> pending_graph_ctxs_;
  std::unordered_map<const llvm::orc::MaterializationResponsibility*,
                     std::shared_ptr<GraphLinkContext>>
      inflight_buffers_;
  std::unordered_map<std::string, CustomSectionState> custom_sections_;
  std::mutex custom_sec_trigger_mu_;
  std::vector<std::string> pending_custom_sec_triggers_;

  std::mutex rt_mu_;
  std::atomic<hotswap::GenerationResourceHandle> next_rt_handle_{1};
  std::unordered_map<hotswap::GenerationResourceHandle,
                     llvm::orc::ResourceTrackerSP>
      resource_trackers_;

  std::atomic<uint64_t> graph_seq_{1};
  std::atomic<uint64_t> bitcode_modules_loaded_{0};
  std::atomic<uint64_t> native_elf_modules_loaded_{0};
  std::atomic<uint64_t> cache_hits_{0};
  std::atomic<uint64_t> cache_misses_{0};
  std::atomic<uint64_t> symbols_resolved_{0};
  bool initialized_ = false;
};

// ============================================================================
// JITEngine Global Active Instance & Lazy Resolve Entry Point
// ============================================================================

static std::atomic<JITEngine*> g_active_jit_engine{nullptr};

}  // namespace llvmvm::jit

extern "C" void* llvmvm_lazy_resolve(uint32_t slot_id) {
  auto* engine =
      llvmvm::jit::g_active_jit_engine.load(std::memory_order_acquire);
  if (!engine) {
    std::cerr << "[llvmvm:lazy] FATAL: no active JITEngine for slot " << slot_id
              << "\n";
    std::abort();
  }
  return engine->resolveLazySlot(slot_id);
}

namespace llvmvm::jit {

// ============================================================================
// JITEngine Public API
// ============================================================================

JITEngine::JITEngine(const VMConfig& cfg,
                     VMArena* arena,
                     const index::ManifestReader* manifest,
                     hotswap::TrampolineTable* trampolines,
                     hotswap::MetadataStore* metadata,
                     ObjectCache* cache,
                     RuntimeShims* shims)
    : impl_(std::make_unique<Impl>()) {
  impl_->cfg_ = cfg;
  impl_->arena_ = arena;
  impl_->manifest_ = manifest;
  impl_->trampolines_ = trampolines;
  impl_->metadata_ = metadata;
  impl_->cache_ = cache;
  impl_->shims_ = shims;
}

JITEngine::~JITEngine() {
  JITEngine* expected = this;
  g_active_jit_engine.compare_exchange_strong(expected, nullptr,
                                              std::memory_order_acq_rel);
  if (impl_ && impl_->es_) {
    impl_->mem_mgr_ = nullptr;
    if (auto err = impl_->es_->endSession()) {
      llvm::consumeError(std::move(err));
    }
  }
}

Error JITEngine::initialize() {
  if (impl_->initialized_) return Error::success();
  if (!impl_->arena_ || !impl_->trampolines_) {
    return Error::make(ErrorCode::InvalidArgument,
                       "JITEngine::initialize requires VMArena and TrampolineTable");
  }

  initLlvmX86TargetOnce();

  impl_->target_triple_ = llvm::sys::getProcessTriple();
  impl_->target_cpu_ = llvm::sys::getHostCPUName().str();
  if (impl_->target_cpu_.empty() || impl_->target_cpu_ == "generic") {
    impl_->target_cpu_ = "x86-64";
  }

  auto ssp = std::make_shared<llvm::orc::SymbolStringPool>();
  auto mem_mgr = std::make_unique<VMArenaJITLinkMemoryManager>(impl_->arena_);
  if (auto err = mem_mgr->initProtectedMemorySlab(); err) {
    return err;
  }
  VMArenaJITLinkMemoryManager* raw_mem_mgr = mem_mgr.get();
  auto epc_or_err = llvm::orc::SelfExecutorProcessControl::Create(
      ssp, nullptr, std::move(mem_mgr));
  if (!epc_or_err) {
    return Error::make(ErrorCode::InternalError,
                       "SelfExecutorProcessControl::Create failed: " +
                           llvmErrToString(epc_or_err.takeError()));
  }

  impl_->mem_mgr_ = raw_mem_mgr;
  if (impl_->shims_ && raw_mem_mgr->protectedMemoryStart() &&
      raw_mem_mgr->protectedMemoryEnd()) {
    impl_->shims_->registerCustomSectionBounds(
        "protected_memory", raw_mem_mgr->protectedMemoryStart(),
        raw_mem_mgr->protectedMemoryEnd());
  }

  impl_->es_ = std::make_unique<llvm::orc::ExecutionSession>(
      std::move(*epc_or_err));
  impl_->es_->setErrorReporter([verbose = impl_->cfg_.verbose](llvm::Error err) {
    std::string msg = llvmErrToString(std::move(err));
    if (verbose) {
      std::cerr << "[llvmvm:jit] ORC error: " << msg << "\n";
    }
  });

  impl_->obj_layer_ = std::make_unique<llvm::orc::ObjectLinkingLayer>(*impl_->es_);

  // Register .eh_frame C++ exception support via JITLink EHFrameRegistrationPlugin.
  auto eh_plugin_or_err =
      llvm::orc::EHFrameRegistrationPlugin::Create(*impl_->es_);
  if (!eh_plugin_or_err) {
    return Error::make(ErrorCode::InternalError,
                       "EHFrameRegistrationPlugin::Create failed: " +
                           llvmErrToString(eh_plugin_or_err.takeError()));
  }
  impl_->obj_layer_->addPlugin(std::move(*eh_plugin_or_err));

  // Register llvmvm's TLS, Trampoline wiring, CodeRange, and CustomSection plugin.
  impl_->plugin_ = std::make_shared<Impl::LLVMVMPlugin>(impl_.get());
  impl_->obj_layer_->addPlugin(impl_->plugin_);

  impl_->guest_jd_ = &impl_->es_->createBareJITDylib("llvmvm.guest");

  // Populate external libraries & native ELF TLS symbol set from open manifest.
  if (impl_->manifest_ && impl_->manifest_->isOpen()) {
    impl_->native_elf_tls_symbols_ = impl_->manifest_->getNativeTlsSymbols();
    if (impl_->shims_) {
      std::string_view base = impl_->manifest_->baseDir();
      if (!base.empty()) {
        impl_->shims_->externalLibs().setOriginDir(std::string(base));
      }
      for (const auto& rp : impl_->manifest_->getRPaths()) {
        impl_->shims_->externalLibs().addRPath(rp);
      }
      for (const auto& lib : impl_->manifest_->getExternalLibs()) {
        (void)impl_->shims_->externalLibs().loadLibrary(lib);
      }
    }
  }

  impl_->guest_jd_->addGenerator(
      std::make_unique<Impl::ManifestDefGenerator>(impl_.get()));

  // Register our x86_64 SysV ABI lazy-compile resolver with TrampolineTable.
  g_active_jit_engine.store(this, std::memory_order_release);
  impl_->trampolines_->setLazyResolverEntry(
      reinterpret_cast<void*>(&__llvmvm_lazy_resolve_asm));

  impl_->initialized_ = true;
  return Error::success();
}

void JITEngine::setTier0ClosureProvider(Tier0ClosureProvider provider) {
  impl_->tier0_provider_ = std::move(provider);
}

Error JITEngine::materializeModule(ModuleId module_id) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);
  return impl_->materializeModule(module_id);
}

Error JITEngine::materializeConstructors(InitRunner* init_runner) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  if (!init_runner || !impl_->manifest_ || !impl_->manifest_->isOpen()) {
    return Error::success();
  }
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);

  auto ctor_entries = impl_->manifest_->getConstructors();
  if (ctor_entries.empty()) return Error::success();

  // Deduplicate unique module IDs while preserving manifest ctor records.
  std::vector<ModuleId> unique_mods;
  std::unordered_set<ModuleId> seen;
  for (const auto& ce : ctor_entries) {
    if (seen.insert(ce.module_id).second) {
      unique_mods.push_back(ce.module_id);
    }
  }

  // Materialize all unique ctor modules in parallel (up to 32 threads)!
  if (auto err = impl_->materializeModulesBatch(unique_mods); err) {
    return err;
  }
  // Trigger emission of any native ELF ctor modules so PostFixupPasses extracts `.init_array*`.
  for (ModuleId mid : unique_mods) {
    auto desc_opt = impl_->manifest_->getModule(mid);
    if (desc_opt && desc_opt->kind == index::ManifestModuleKind::NativeElf) {
      std::string trig = "__llvmvm_native_init_mod_" + std::to_string(mid);
      auto trig_res = impl_->lookupAll(trig);
      if (!trig_res) llvm::consumeError(trig_res.takeError());
    }
  }

  // Populate InitRunner in strict (priority, link_order) order.
  for (const auto& ce : ctor_entries) {
    std::vector<std::pair<uint32_t, std::string>> bc_ctors;
    std::vector<std::pair<uint32_t, void (*)()>> native_ctors;
    {
      std::lock_guard<std::mutex> lock(impl_->mod_mu_);
      auto it = impl_->mod_states_.find(ce.module_id);
      if (it != impl_->mod_states_.end()) {
        bc_ctors = it->second.bitcode_ctors;
        native_ctors = it->second.native_ctors;
      }
    }
    for (const auto& [prio, sym_name] : bc_ctors) {
      CtorRecord rec;
      rec.priority = prio;
      rec.link_order = ce.link_order;
      rec.module_id = ce.module_id;
      rec.symbol_name = sym_name;
      init_runner->addConstructor(std::move(rec));
    }
    for (const auto& [prio, fn_ptr] : native_ctors) {
      CtorRecord rec;
      rec.priority = prio;
      rec.link_order = ce.link_order;
      rec.module_id = ce.module_id;
      rec.fn_ptr = fn_ptr;
      init_runner->addConstructor(std::move(rec));
    }
  }

  return Error::success();
}

Result<void*> JITEngine::lookupCanonical(std::string_view symbol_name) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  if (symbol_name.empty()) {
    return Error::make(ErrorCode::InvalidArgument, "Empty symbol name");
  }
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);

  auto sym_or_err = impl_->lookupAll(symbol_name);
  if (!sym_or_err) {
    return Error::make(ErrorCode::NotFound,
                       "Symbol lookup failed for '" + std::string(symbol_name) +
                           "': " + llvmErrToString(sym_or_err.takeError()));
  }
  impl_->drainPendingCustomSectionTriggers();
  return sym_or_err->getAddress().toPtr<void*>();
}

Result<hotswap::CompiledSwapArtifact> JITEngine::compileModuleForSwap(
    const hotswap::SwapModuleInput& input,
    GenerationId new_generation,
    const std::unordered_map<std::string, void*>& preserved_globals) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  if (new_generation < 2) {
    return Error::make(ErrorCode::InvalidArgument,
                       "compileModuleForSwap requires new_generation >= 2");
  }
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);

  // 1. Load replacement bitcode module into a private LLVMContext.
  auto file_buf_or_ec = llvm::MemoryBuffer::getFile(input.bitcode_path);
  if (!file_buf_or_ec) {
    return Error::make(ErrorCode::IOError,
                       "compileModuleForSwap: failed to read '" +
                           input.bitcode_path +
                           "': " + file_buf_or_ec.getError().message());
  }

  llvm::LLVMContext ctx;
  auto loaded_res = ir::BitcodeLoader::loadSubModuleFromMemory(
      (*file_buf_or_ec)->getMemBufferRef(), input.sub_module_index, ctx,
      input.module_id.empty() ? input.bitcode_path : input.module_id);
  if (!loaded_res.ok()) return loaded_res.error();

  llvm::Module& M = *loaded_res.value().module;
  const std::string mod_id =
      input.module_id.empty() ? input.bitcode_path : input.module_id;

  // 2. Extract fresh ModuleMetadataExtract BEFORE passes mutate IR.
  hotswap::ModuleMetadataExtract meta = ir::extractModuleMetadata(
      M, mod_id, loaded_res.value().bitcode_sha256);
  meta.provenance.generation = new_generation;

  // 3. Run LowerLTOIntrinsics -> TLSModel -> HotswapRewrite (with preserved_globals & gen>=2).
  if (auto err = ir::runLowerLTOIntrinsicsPass(M); err) return err;
  if (auto err = ir::runTLSModelPass(M, impl_->native_elf_tls_symbols_); err) {
    return err;
  }

  ir::HotswapPassOptions hopts;
  hopts.module_id = mod_id;
  hopts.generation = new_generation;
  hopts.preserved_globals = preserved_globals;
  hopts.suppress_existing_ctors = true;
  for (const auto& [gname, _] : preserved_globals) {
    hopts.already_initialized_globals.insert(gname);
  }
  if (impl_->metadata_) {
    for (const auto& sym : impl_->metadata_->listModuleSymbols(mod_id)) {
      if (sym.kind == SymbolKind::GlobalVar || sym.kind == SymbolKind::TLS ||
          sym.kind == SymbolKind::VTable) {
        hopts.already_initialized_globals.insert(sym.mangled_name);
      }
    }
  }
  hopts.rewrite_calls_through_trampolines = true;

  auto rewrite_res = ir::runHotswapRewritePass(M, hopts);
  if (!rewrite_res.ok()) return rewrite_res.error();

  meta.trampoline_bindings = rewrite_res.value().trampoline_bindings;
  meta.ctors = rewrite_res.value().ctors;

  // 4. Emit relocatable ELF .o in memory (never cached under gen 1 key).
  auto obj_res = emitObjectFromModule(M, impl_->target_triple_, impl_->target_cpu_,
                                      impl_->cfg_.codegen_opt_level,
                                      /*use_emulated_tls=*/true);
  if (!obj_res.ok()) return obj_res.error();

  // 5. Normalize ELF (unify duplicate SHF_ALLOC section permissions like protected_memory)
  //    & parse LinkGraph + bind preserved globals & existing trampoline stubs locally.
  auto norm_obj_res = ir::BitcodeLoader::normalizeNativeElfObject(
      obj_res.value()->getMemBufferRef());
  if (!norm_obj_res.ok()) return norm_obj_res.error();
  auto normalized_obj_buf = std::move(norm_obj_res.value());

  const std::string graph_name =
      mod_id + "#gen" + std::to_string(new_generation) + "#" +
      std::to_string(impl_->graph_seq_.fetch_add(1, std::memory_order_relaxed));
  auto buf_ref = llvm::MemoryBufferRef(normalized_obj_buf->getBuffer(), graph_name);
  auto graph_or_err = llvm::jitlink::createLinkGraphFromObject(
      buf_ref, impl_->es_->getSymbolStringPool());
  if (!graph_or_err) {
    return Error::make(ErrorCode::LinkError,
                       "compileModuleForSwap: createLinkGraphFromObject failed: " +
                           llvmErrToString(graph_or_err.takeError()));
  }
  std::unique_ptr<llvm::jitlink::LinkGraph> G = std::move(*graph_or_err);

  // Index external symbols in G.
  std::unordered_map<std::string_view, llvm::jitlink::Symbol*> ext_by_name;
  for (auto* Sym : G->external_symbols()) {
    if (Sym->hasName() && !(*Sym->getName()).empty()) {
      ext_by_name[*Sym->getName()] = Sym;
    }
  }

  // Bind preserved globals (including EmulatedTLS `__emutls_v.<name>`) directly as local
  // absolutes in G so references resolve to existing live memory without touching JITDylib.
  for (const auto& [gname, live_addr] : preserved_globals) {
    if (!live_addr) continue;
    auto it = ext_by_name.find(gname);
    if (it != ext_by_name.end()) {
      G->makeAbsolute(*it->second, llvm::orc::ExecutorAddr::fromPtr(live_addr));
      ext_by_name.erase(it);
    }
    std::string emu_name = "__emutls_v." + gname;
    auto eit = ext_by_name.find(emu_name);
    if (eit != ext_by_name.end()) {
      G->makeAbsolute(*eit->second, llvm::orc::ExecutorAddr::fromPtr(live_addr));
      ext_by_name.erase(eit);
    }
  }

  // 6. Create dedicated ResourceTracker for rollback/reclamation, bind symbols, and
  //    submit G to ObjectLinkingLayer while holding sym_claim_mu_ so concurrent threads
  //    cannot race with DuplicateDefinition during live hotswap!
  auto rt = impl_->guest_jd_->createResourceTracker();
  hotswap::GenerationResourceHandle handle =
      impl_->next_rt_handle_.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(impl_->rt_mu_);
    impl_->resource_trackers_[handle] = rt;
  }

  auto graph_ctx = std::make_shared<Impl::GraphLinkContext>();
  graph_ctx->backing_buffer = std::move(normalized_obj_buf);
  graph_ctx->graph_name = graph_name;
  graph_ctx->module_id = mod_id;
  graph_ctx->generation = new_generation;
  graph_ctx->is_native_elf = false;
  graph_ctx->trampoline_bindings = rewrite_res.value().trampoline_bindings;
  graph_ctx->capture_for_swap = true;

  llvm::orc::SymbolLookupSet probe_set;
  Error add_err = Error::success();
  {
    std::lock_guard<std::mutex> lock(impl_->sym_claim_mu_);
    std::vector<std::string> newly_claimed;

    // Map versioned body symbols & ensure newly introduced functions get trampoline slots.
    std::unordered_set<std::string> body_names;
    for (const auto& [canon, body] : rewrite_res.value().trampoline_bindings) {
      body_names.insert(body);

      auto existing_slot = impl_->trampolines_->lookupSlot(canon);
      SlotId slot = kInvalidSlotId;
      bool is_new_fn = false;
      if (existing_slot) {
        slot = *existing_slot;
      } else {
        auto slot_res = impl_->trampolines_->getOrCreateSlot(canon, nullptr);
        if (!slot_res.ok()) {
          for (const auto& s : newly_claimed) impl_->claimed_symbols_.erase(s);
          add_err = slot_res.error();
          break;
        }
        slot = slot_res.value();
        if (void* lazy_stub = impl_->trampolines_->getOrCreateLazyStub(slot)) {
          std::lock_guard<std::mutex> llock(impl_->lazy_mu_);
          auto& entry = impl_->lazy_slots_[slot];
          if (entry.canonical_name.empty()) {
            entry.canonical_name = canon;
            entry.module_id = kInvalidModuleId;
            entry.lazy_stub_addr = lazy_stub;
          }
          impl_->canon_to_body_sym_[canon] = body;
        }
        is_new_fn = true;
      }
      void* stub_addr = impl_->trampolines_->getStubAddr(slot);

      auto eit = ext_by_name.find(canon);
      if (eit != ext_by_name.end()) {
        llvm::jitlink::Symbol* sym = eit->second;
        G->makeAbsolute(*sym, llvm::orc::ExecutorAddr::fromPtr(stub_addr));
        if (is_new_fn && impl_->claimed_symbols_.insert(canon).second) {
          newly_claimed.push_back(canon);
          sym->setScope(llvm::jitlink::Scope::Default);
          sym->setLinkage(llvm::jitlink::Linkage::Strong);
          sym->setLive(true);
        }
        ext_by_name.erase(eit);
      } else if (is_new_fn && impl_->claimed_symbols_.insert(canon).second) {
        newly_claimed.push_back(canon);
        G->addAbsoluteSymbol(G->intern(canon),
                             llvm::orc::ExecutorAddr::fromPtr(stub_addr), 0,
                             llvm::jitlink::Linkage::Strong,
                             llvm::jitlink::Scope::Default, /*IsLive=*/true);
      }
    }

    if (!add_err) {
      // Ensure every versioned body symbol stays live and exported so we can resolve its address;
      // deduplicate any non-versioned symbols that are already claimed in JITDylib, and promote
      // Scope::Hidden -> Scope::Default on winning defined symbols.
      std::vector<llvm::jitlink::Symbol*> defined_snapshot(
          G->defined_symbols().begin(), G->defined_symbols().end());
      for (auto* Sym : defined_snapshot) {
        if (!Sym->hasName() || (*Sym->getName()).empty() ||
            Sym->getScope() == llvm::jitlink::Scope::Local) {
          continue;
        }
        std::string sname((*Sym->getName()).data(), (*Sym->getName()).size());
        if (body_names.count(sname)) {
          Sym->setLive(true);
          if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
            Sym->setScope(llvm::jitlink::Scope::Default);
          }
          probe_set.add(impl_->es_->intern(sname));
          if (impl_->claimed_symbols_.insert(sname).second) {
            newly_claimed.push_back(sname);
          }
        } else if (sname.starts_with("DW.ref.")) {
          // Keep DWARF personality indirection pointers (e.g. DW.ref.__gxx_personality_v0)
          // local to this generation so reclaiming an earlier generation's ResourceTracker
          // never unmaps a personality pointer referenced by this generation's .eh_frame!
          Sym->setScope(llvm::jitlink::Scope::Local);
        } else if (impl_->claimed_symbols_.count(sname)) {
          // Already defined in an earlier generation (e.g. weak ODR constant); redirect externally.
          if (!ext_by_name.count(sname)) {
            G->makeExternal(*Sym);
            ext_by_name[*Sym->getName()] = Sym;
          } else {
            Sym->setScope(llvm::jitlink::Scope::Local);
          }
        } else {
          if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
            Sym->setScope(llvm::jitlink::Scope::Default);
          }
          impl_->claimed_symbols_.insert(sname);
          newly_claimed.push_back(sname);
          probe_set.add(impl_->es_->intern(sname));
        }
      }

      {
        std::lock_guard<std::mutex> plock(impl_->plugin_mu_);
        impl_->pending_graph_ctxs_[graph_name] = graph_ctx;
      }

      if (auto err = impl_->obj_layer_->add(rt, std::move(G))) {
        {
          std::lock_guard<std::mutex> plock(impl_->plugin_mu_);
          impl_->pending_graph_ctxs_.erase(graph_name);
        }
        for (const auto& s : newly_claimed) impl_->claimed_symbols_.erase(s);
        add_err = Error::make(
            ErrorCode::LinkError,
            "compileModuleForSwap: ObjectLinkingLayer::add failed: " +
                llvmErrToString(std::move(err)));
      }
    }
  }
  if (add_err) {
    reclaimResource(handle);
    return add_err;
  }

  // Wait for EVERY winning symbol in this swap generation (and its own transitive
  // dependencies under LLVM 23's per-block SymbolDependenceGroups) to reach
  // SymbolState::Ready BEFORE returning to HotswapManager!
  if (!probe_set.empty()) {
    auto probe_res = impl_->es_->lookup(
        llvm::orc::JITDylibSearchOrder{
            {impl_->guest_jd_, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
        std::move(probe_set));
    if (!probe_res) {
      reclaimResource(handle);
      return Error::make(ErrorCode::LinkError,
                         "compileModuleForSwap: linking swap generation failed: " +
                             llvmErrToString(probe_res.takeError()));
    }
  }

  // 7. Build CompiledSwapArtifact from captured addresses.
  hotswap::CompiledSwapArtifact artifact;
  artifact.module_id = mod_id;
  artifact.generation = new_generation;
  artifact.metadata = std::move(meta);
  artifact.code_ranges = graph_ctx->captured_code_ranges;
  artifact.approx_bytes = graph_ctx->captured_bytes;
  artifact.resource_handle = handle;

  for (const auto& [canon, body] : rewrite_res.value().trampoline_bindings) {
    auto it = graph_ctx->captured_symbols.find(body);
    if (it != graph_ctx->captured_symbols.end() && it->second) {
      artifact.compiled_functions.emplace_back(canon, it->second, Tier::Tier1Jit);
    }
  }

  // Resolve newly introduced constructor function pointers (targeting their new gen bodies directly).
  for (const auto& [prio, ctor_canon] : rewrite_res.value().ctors) {
    (void)prio;
    std::string ctor_body = makeVersionedBodyName(ctor_canon, new_generation);
    auto it = graph_ctx->captured_symbols.find(ctor_body);
    if (it != graph_ctx->captured_symbols.end() && it->second) {
      artifact.new_ctors.push_back(reinterpret_cast<void (*)()>(it->second));
    }
  }

  return artifact;
}

void JITEngine::reclaimResource(hotswap::GenerationResourceHandle handle) {
  if (handle == hotswap::kInvalidResourceHandle) return;
  llvm::orc::ResourceTrackerSP rt;
  {
    std::lock_guard<std::mutex> lock(impl_->rt_mu_);
    auto it = impl_->resource_trackers_.find(handle);
    if (it == impl_->resource_trackers_.end()) return;
    rt = std::move(it->second);
    impl_->resource_trackers_.erase(it);
  }
  if (rt) {
    if (auto err = rt->remove()) {
      llvm::consumeError(std::move(err));
    }
  }
}

Error JITEngine::defineAbsoluteSymbol(std::string_view name, void* addr) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  std::lock_guard<std::mutex> lock(impl_->sym_claim_mu_);
  llvm::orc::SymbolMap syms;
  syms[impl_->es_->intern(name)] = llvm::orc::ExecutorSymbolDef(
      llvm::orc::ExecutorAddr::fromPtr(addr), llvm::JITSymbolFlags::Exported);
  if (auto err = impl_->guest_jd_->define(
          llvm::orc::absoluteSymbols(std::move(syms)))) {
    return Error::make(ErrorCode::LinkError,
                       "defineAbsoluteSymbol('" + std::string(name) +
                           "') failed: " + llvmErrToString(std::move(err)));
  }
  impl_->claimed_symbols_.insert(std::string(name));
  return Error::success();
}

void* JITEngine::resolveLazySlot(SlotId slot_id) {
  return impl_->resolveLazySlot(slot_id);
}

void JITEngine::lockForFork() { pthread_rwlock_wrlock(&impl_->fork_mu_); }
void JITEngine::unlockAfterForkParent() { pthread_rwlock_unlock(&impl_->fork_mu_); }
void JITEngine::unlockAfterForkChild() {
  // Re-initialize rwlock in child (only 1 thread exists right after fork(), and glibc
  // pthread_rwlock_t stores the parent writer TID so unlock() in child is invalid!).
  pthread_rwlock_init(&impl_->fork_mu_, nullptr);
  if (impl_->mem_mgr_) {
    impl_->mem_mgr_->reinitAfterForkChild();
  }
}

JITStats JITEngine::stats() const {
  JITStats st;
  st.bitcode_modules_loaded =
      impl_->bitcode_modules_loaded_.load(std::memory_order_relaxed);
  st.native_elf_modules_loaded =
      impl_->native_elf_modules_loaded_.load(std::memory_order_relaxed);
  st.cache_hits = impl_->cache_hits_.load(std::memory_order_relaxed);
  st.cache_misses = impl_->cache_misses_.load(std::memory_order_relaxed);
  st.symbols_resolved =
      impl_->symbols_resolved_.load(std::memory_order_relaxed);
  return st;
}

}  // namespace llvmvm::jit
