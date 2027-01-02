#include "llvmvm/jit/jit_engine.h"

#include <malloc.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/JITLink/JITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/JITLink/x86_64.h>
#include <llvm/ExecutionEngine/Orc/AbsoluteSymbols.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/Debugging/ELFDebugObjectPlugin.h>
#include <llvm/ExecutionEngine/Orc/EHFrameRegistrationPlugin.h>
#include <llvm/ExecutionEngine/Orc/LinkGraphLayer.h>
#include <llvm/ExecutionEngine/Orc/LinkGraphLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/SelfExecutorProcessControl.h>
#include <llvm/ExecutionEngine/Orc/Shared/AllocationActions.h>
#include <llvm/ExecutionEngine/Orc/Shared/MemoryFlags.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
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

#include "llvmvm/core/util.h"
#include "llvmvm/ir/loader.h"
#include "llvmvm/ir/passes.h"
#include "llvmvm/jit/crash_handler.h"
#include "llvmvm/jit/demand_compiler.h"
#include "llvmvm/jit/descendant_tracker.h"
#include "llvmvm/jit/symbol_registry.h"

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

bool moduleUsesExceptions(const llvm::Module& M) {
  for (const auto& F : M) {
    if (!F.isDeclaration() && F.hasPersonalityFn()) return true;
  }
  return false;
}

uint8_t resolveSwapOptLevel(int8_t req) {
  if (req >= 0 && req <= 3) return static_cast<uint8_t>(req);
  if (const char* env = std::getenv("LLVMVM_SWAP_OPT")) {
    if (env[0] >= '0' && env[0] <= '3' && env[1] == '\0') {
      return static_cast<uint8_t>(env[0] - '0');
    }
  }
  return 0;  // Default to FastISel (CodeGenOptLevel::None) for minimal swap latency.
}

using SteadyClock = std::chrono::steady_clock;

uint64_t elapsedNs(SteadyClock::time_point start) {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(SteadyClock::now() - start)
          .count());
}

double elapsedMs(SteadyClock::time_point start) {
  return std::chrono::duration<double, std::milli>(SteadyClock::now() - start).count();
}

struct ScopedProfileNs {
  std::atomic<uint64_t>* counter = nullptr;
  SteadyClock::time_point start{};
  ScopedProfileNs(bool enabled, std::atomic<uint64_t>& c) {
    if (enabled) {
      counter = &c;
      start = SteadyClock::now();
    }
  }
  ~ScopedProfileNs() {
    if (counter) {
      counter->fetch_add(elapsedNs(start), std::memory_order_relaxed);
    }
  }
  ScopedProfileNs(const ScopedProfileNs&) = delete;
  ScopedProfileNs& operator=(const ScopedProfileNs&) = delete;
};

int64_t getFileMtimeNs(const std::string& path) {
  struct stat st{};
  if (::stat(path.c_str(), &st) != 0) return -1;
  return static_cast<int64_t>(st.st_mtim.tv_sec) * 1'000'000'000LL +
         static_cast<int64_t>(st.st_mtim.tv_nsec);
}

std::string_view stripLeadingDotSlashes(std::string_view sv) {
  while (true) {
    if (sv.starts_with("./")) {
      sv.remove_prefix(2);
    } else if (sv.starts_with("../")) {
      sv.remove_prefix(3);
    } else {
      break;
    }
  }
  return sv;
}

std::string_view stripSubModuleSuffix(std::string_view sv) {
  size_t hash = sv.rfind('#');
  if (hash == std::string_view::npos || hash + 1 >= sv.size()) return sv;
  for (size_t i = hash + 1; i < sv.size(); ++i) {
    if (sv[i] < '0' || sv[i] > '9') return sv;
  }
  return sv.substr(0, hash);
}

bool pathEndsWithComponent(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || haystack.size() < needle.size()) return false;
  if (haystack == needle) return true;
  const size_t pos = haystack.size() - needle.size();
  if (haystack.substr(pos) != needle) return false;
  const char prev = haystack[pos - 1];
  return prev == '/' || prev == '(';
}

bool matchesDeferredHint(std::string_view mod_id,
                         std::string_view source_file,
                         std::string_view hint,
                         std::string_view hint_norm,
                         bool hint_has_hash,
                         std::string_view manifest_sym_mod_id) {
  if (!manifest_sym_mod_id.empty() && mod_id == manifest_sym_mod_id) return true;
  if (mod_id == hint) return true;
  if (hint_has_hash) {
    if (pathEndsWithComponent(mod_id, hint_norm)) return true;
  } else {
    std::string_view mod_base = stripSubModuleSuffix(mod_id);
    if (pathEndsWithComponent(mod_base, hint_norm)) return true;
    // Handle archive member canonical IDs like `libfoo.a(dir/bar.o)#0`.
    if (mod_base.ends_with(")") && mod_base.find('(') != std::string_view::npos) {
      std::string_view unwrapped = mod_base.substr(0, mod_base.size() - 1);
      if (pathEndsWithComponent(unwrapped, hint_norm)) return true;
    }
  }
  if (!source_file.empty()) {
    std::string_view src_norm = stripLeadingDotSlashes(source_file);
    if (pathEndsWithComponent(src_norm, hint_norm) ||
        pathEndsWithComponent(hint_norm, src_norm)) {
      return true;
    }
  }
  return false;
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
  // Sub-page bump slab parameters for gen-1 `MemLifetime::Standard` segments.
  // Eliminates 4 KiB rounding waste & tens of thousands of kernel VMAs / mprotects.
  static constexpr size_t kGen1SlabSize = VMArena::kHugePageSize;
  static constexpr size_t kGen1SlabMaxSeg = 512 * 1024;

  struct Gen1Slab {
    char* guest_base = nullptr;
    char* rw_alias = nullptr;  // Same as guest_base for RW pool; separate mmap for RX/R memfd.
    size_t size = 0;
    size_t offset = 0;
    bool is_shared_memfd = false;
    bool full = false;
    uint32_t active_writers = 0;
  };

  struct SlabWriterRef {
    uint8_t pool_idx = 0;
    uint32_t slab_idx = 0;
  };

  struct Gen1SlabPool {
    int guest_prot = PROT_READ;
    bool use_memfd = false;
    std::vector<Gen1Slab> slabs;  // Active slab is slabs.back() when offset < size.
    bool filled_one = false;      // Since this process started or was forked.
  };

  VMArenaJITLinkMemoryManager(VMArena* arena, bool hugepages)
      : arena_(arena),
        hugepages_(hugepages),
        page_size_(static_cast<size_t>(::sysconf(_SC_PAGESIZE))) {
    slab_pools_[0].guest_prot = PROT_READ | PROT_EXEC;
    slab_pools_[0].use_memfd = true;
    slab_pools_[1].guest_prot = PROT_READ;
    slab_pools_[1].use_memfd = true;
    slab_pools_[2].guest_prot = PROT_READ | PROT_WRITE;
    slab_pools_[2].use_memfd = false;
    initWipeOnForkSentinel();
  }

  ~VMArenaJITLinkMemoryManager() override {
    {
      std::lock_guard<std::mutex> lock(slab_mu_);
      for (auto& pool : slab_pools_) {
        for (auto& s : pool.slabs) {
          if (s.is_shared_memfd && s.rw_alias && s.rw_alias != MAP_FAILED) {
            ::munmap(s.rw_alias, s.size);
          }
          if (s.guest_base && s.size > 0 && arena_) {
            (void)arena_->freeJitPages(s.guest_base, s.size);
          }
        }
        pool.slabs.clear();
      }
    }
    if (wipe_sentinel_ && wipe_sentinel_ != MAP_FAILED) {
      ::munmap(wipe_sentinel_, page_size_);
      wipe_sentinel_ = nullptr;
    }
    if (pm_rw_alias_ && pm_rw_alias_ != MAP_FAILED) {
      ::munmap(pm_rw_alias_, pm_size_);
      pm_rw_alias_ = nullptr;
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
            // Both mappings retain the backing object. Don't retain a descriptor number
            // that a forked worker can later replace with a guest IPC endpoint.
            ::close(fd);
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
    {
      std::lock_guard<std::mutex> lock(pm_mu_);
      ensurePmForkPrivateLocked();
    }
    {
      std::lock_guard<std::mutex> lock(slab_mu_);
      detachSharedSlabWritersLocked();
      if (wipe_sentinel_) *wipe_sentinel_ = 1;
      slab_creator_pid_ = static_cast<int32_t>(::getpid());
    }
  }

  void getSlabStats(size_t& slab_count, size_t& used_bytes,
                    size_t& reserved_bytes) const {
    std::lock_guard<std::mutex> lock(slab_mu_);
    slab_count = used_bytes = reserved_bytes = 0;
    for (const auto& pool : slab_pools_) {
      slab_count += pool.slabs.size();
      for (const auto& s : pool.slabs) {
        used_bytes += s.offset;
        reserved_bytes += s.size;
      }
    }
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

  void releaseSlabWriters(const std::vector<SlabWriterRef>& refs) {
    if (refs.empty()) return;
    std::lock_guard<std::mutex> lock(slab_mu_);
    for (const auto& ref : refs) {
      if (ref.pool_idx >= 3) continue;
      auto& pool = slab_pools_[ref.pool_idx];
      if (ref.slab_idx >= pool.slabs.size()) continue;
      Gen1Slab& s = pool.slabs[ref.slab_idx];
      if (s.active_writers > 0 && --s.active_writers == 0 && s.full) {
        sealSlabWriter(s);
      }
    }
  }

  class VMArenaInFlightAlloc final : public InFlightAlloc {
   public:
    VMArenaInFlightAlloc(VMArenaJITLinkMemoryManager& mgr,
                         llvm::jitlink::LinkGraph& G,
                         void* std_base,
                         size_t std_size,
                         void* fin_base,
                         size_t fin_size,
                         std::vector<SegmentRecord> std_segs,
                         std::vector<SlabWriterRef> slab_refs,
                         bool used_slab = false)
        : mgr_(mgr),
          graph_(&G),
          std_base_(std_base),
          std_size_(std_size),
          fin_base_(fin_base),
          fin_size_(fin_size),
          std_segs_(std::move(std_segs)),
          slab_refs_(std::move(slab_refs)),
          used_slab_(used_slab) {}

    ~VMArenaInFlightAlloc() override { releaseWriters(); }

    void finalize(OnFinalizedFunction OnFinalized) override {
      if (used_slab_) {
        std::atomic_thread_fence(std::memory_order_release);
      }
      for (const auto& seg : std_segs_) {
        if (seg.size == 0) continue;
        if (auto err = mgr_.arena_->protectPages(seg.addr, seg.size,
                                                 memProtToPosix(seg.prot));
            err) {
          releaseWriters();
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
        releaseWriters();
        OnFinalized(dealloc_actions.takeError());
        return;
      }

      releaseWriters();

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
      releaseWriters();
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
    void releaseWriters() {
      if (!slab_refs_.empty()) {
        mgr_.releaseSlabWriters(slab_refs_);
        slab_refs_.clear();
      }
    }

    VMArenaJITLinkMemoryManager& mgr_;
    llvm::jitlink::LinkGraph* graph_ = nullptr;
    void* std_base_ = nullptr;
    size_t std_size_ = 0;
    void* fin_base_ = nullptr;
    size_t fin_size_ = 0;
    std::vector<SegmentRecord> std_segs_;
    std::vector<SlabWriterRef> slab_refs_;
    bool used_slab_ = false;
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

    // For gen-1 LinkGraphs (never reclaimed individually), sub-page pack Standard
    // segments <= kGen1SlabMaxSeg into per-protection 2 MiB slabs to eliminate
    // 4 KiB page rounding waste and tens of thousands of kernel VMAs / mprotects.
    const bool allow_slab =
        llvm::StringRef(G.getName()).contains("#g1#") && !slab_disabled_;
    bool used_slab = false;
    std::vector<SlabWriterRef> slab_refs;
    size_t std_total_pages = 0;
    size_t fin_total_pages = 0;
    llvm::SmallVector<std::pair<llvm::orc::AllocGroup, llvm::jitlink::BasicLayout::Segment*>, 8>
        paged_segs;

    for (auto& [ag, seg] : BL.segments()) {
      const size_t total = seg.ContentSize + seg.ZeroFillSize;
      if (allow_slab &&
          ag.getMemLifetime() == llvm::orc::MemLifetime::Standard &&
          total > 0 && total <= kGen1SlabMaxSeg &&
          seg.Alignment.value() <= page_size_) {
        char* guest_ptr = nullptr;
        char* work_ptr = nullptr;
        const size_t align = std::max<size_t>(16, seg.Alignment.value());
        if (allocFromGen1Slab(ag.getMemProt(), total, align, &guest_ptr,
                              &work_ptr, &slab_refs)) {
          seg.Addr = llvm::orc::ExecutorAddr::fromPtr(guest_ptr);
          seg.WorkingMem = work_ptr;
          if (seg.ZeroFillSize > 0) {
            std::memset(work_ptr + seg.ContentSize, 0, seg.ZeroFillSize);
          }
          used_slab = true;
          continue;
        }
      }
      if (seg.Alignment.value() > page_size_) {
        releaseSlabWriters(slab_refs);
        OnAllocated(llvm::make_error<llvm::StringError>(
            "VMArenaJITLinkMemoryManager: segment alignment exceeds page size",
            llvm::inconvertibleErrorCode()));
        return;
      }
      const size_t seg_total = llvm::alignTo(total, page_size_);
      if (ag.getMemLifetime() == llvm::orc::MemLifetime::Standard) {
        std_total_pages += seg_total;
      } else {
        fin_total_pages += seg_total;
      }
      paged_segs.emplace_back(ag, &seg);
    }

    void* std_base = nullptr;
    if (std_total_pages > 0) {
      auto res = arena_->allocateJitPages(std_total_pages, page_size_);
      if (!res.ok()) {
        releaseSlabWriters(slab_refs);
        OnAllocated(llvm::make_error<llvm::StringError>(
            "VMArena allocateJitPages(standard) failed: " + res.error().message,
            llvm::inconvertibleErrorCode()));
        return;
      }
      std_base = res.value();
    }

    void* fin_base = nullptr;
    if (fin_total_pages > 0) {
      auto res = arena_->allocateJitPages(fin_total_pages, page_size_);
      if (!res.ok()) {
        if (std_base) (void)arena_->freeJitPages(std_base, std_total_pages);
        releaseSlabWriters(slab_refs);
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
    std_segs.reserve(paged_segs.size());

    for (auto& [ag, seg_ptr] : paged_segs) {
      auto& seg = *seg_ptr;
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
      if (fin_base) (void)arena_->freeJitPages(fin_base, fin_total_pages);
      if (std_base) (void)arena_->freeJitPages(std_base, std_total_pages);
      releaseSlabWriters(slab_refs);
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
        if (fin_base) (void)arena_->freeJitPages(fin_base, fin_total_pages);
        if (std_base) (void)arena_->freeJitPages(std_base, std_total_pages);
        releaseSlabWriters(slab_refs);
        OnAllocated(std::move(err));
        return;
      }
    }

    OnAllocated(std::make_unique<VMArenaInFlightAlloc>(
        *this, G, std_base, std_total_pages, fin_base,
        fin_total_pages, std::move(std_segs), std::move(slab_refs), used_slab));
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
    if (!pm_base_ || !pm_rw_alias_ || pm_rw_alias_ == pm_base_) {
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
    ::close(new_fd);
    if (new_guest != pm_base_) {
      ::munmap(new_rw, pm_size_);
      return;
    }
    ::munmap(pm_rw_alias_, pm_size_);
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

  void initWipeOnForkSentinel() {
#if defined(MADV_WIPEONFORK)
    void* p = ::mmap(nullptr, page_size_, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) {
      if (::madvise(p, page_size_, MADV_WIPEONFORK) == 0) {
        wipe_sentinel_ = static_cast<uint32_t*>(p);
        *wipe_sentinel_ = 1;
        return;
      }
      ::munmap(p, page_size_);
    }
#endif
    slab_creator_pid_ = static_cast<int32_t>(::getpid());
  }

  void ensureSlabsForkPrivateLocked() {
    if (wipe_sentinel_) {
      if (*wipe_sentinel_ == 1) return;
      detachSharedSlabWritersLocked();
      *wipe_sentinel_ = 1;
      return;
    }
    const int32_t cur = static_cast<int32_t>(::getpid());
    if (cur == slab_creator_pid_) return;
    detachSharedSlabWritersLocked();
    slab_creator_pid_ = cur;
  }

  // After fork(), detach RW aliases on all shared memfd RX/R slabs and mark them sealed
  // so parent & child safely share already-linked RX/R pages without ever racing writes.
  void detachSharedSlabWritersLocked() {
    for (auto& pool : slab_pools_) {
      pool.filled_one = false;
      if (!pool.use_memfd) continue;
      for (auto& s : pool.slabs) {
        if (s.is_shared_memfd && s.rw_alias && s.rw_alias != MAP_FAILED) {
          ::munmap(s.rw_alias, s.size);
          s.rw_alias = nullptr;
        }
        s.full = true;
        s.active_writers = 0;
      }
    }
  }

  static void sealSlabWriter(Gen1Slab& s) {
    if (s.is_shared_memfd && s.rw_alias && s.rw_alias != MAP_FAILED) {
      ::munmap(s.rw_alias, s.size);
      s.rw_alias = nullptr;
    }
  }

  // Maps a slab's writable alias at a huge page boundary: the first write through it decides which
  // page size backs the slab. Returns MAP_FAILED on error.
  static void* mapSlabWriter(int fd) {
    auto* mem = static_cast<char*>(::mmap(nullptr, 2 * kGen1SlabSize, PROT_NONE,
                                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (mem == MAP_FAILED) return MAP_FAILED;
    const auto addr = reinterpret_cast<uintptr_t>(mem);
    const size_t lead = llvm::alignTo(addr, kGen1SlabSize) - addr;
    if (lead > 0) ::munmap(mem, lead);
    ::munmap(mem + lead + kGen1SlabSize, kGen1SlabSize - lead);
    void* rw = ::mmap(mem + lead, kGen1SlabSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
                      fd, 0);
    if (rw == MAP_FAILED) ::munmap(mem + lead, kGen1SlabSize);
    return rw;
  }

  bool allocFromGen1Slab(llvm::orc::MemProt mp,
                         size_t size,
                         size_t align,
                         char** guest_out,
                         char** work_out,
                         std::vector<SlabWriterRef>* refs_out) {
    const unsigned bits = static_cast<unsigned>(mp);
    int pool_idx = -1;
    const bool r = (bits & static_cast<unsigned>(llvm::orc::MemProt::Read)) != 0;
    const bool w = (bits & static_cast<unsigned>(llvm::orc::MemProt::Write)) != 0;
    const bool x = (bits & static_cast<unsigned>(llvm::orc::MemProt::Exec)) != 0;
    if (r && x && !w) {
      pool_idx = 0;
    } else if (r && !w && !x) {
      pool_idx = 1;
    } else if (r && w && !x) {
      pool_idx = 2;
    } else {
      return false;
    }

    std::lock_guard<std::mutex> lock(slab_mu_);
    ensureSlabsForkPrivateLocked();
    Gen1SlabPool& pool = slab_pools_[pool_idx];

    if (!pool.slabs.empty()) {
      Gen1Slab& cur = pool.slabs.back();
      if (!cur.full && cur.rw_alias != nullptr) {
        size_t off = llvm::alignTo(cur.offset, align);
        if (off + size <= cur.size) {
          cur.offset = off + size;
          if (cur.is_shared_memfd && refs_out) {
            ++cur.active_writers;
            refs_out->push_back({static_cast<uint8_t>(pool_idx),
                                 static_cast<uint32_t>(pool.slabs.size() - 1)});
          }
          *guest_out = cur.guest_base + off;
          *work_out = cur.rw_alias + off;
          return true;
        }
        // Mark previous slab full; defer unmapping its RW alias/fd until all
        // in-flight LinkGraphs referencing it reach finalize() or abandon().
        cur.full = true;
        pool.filled_one = true;
        if (cur.active_writers == 0) {
          sealSlabWriter(cur);
        }
      }
    }

    auto res = arena_->allocateJitPages(kGen1SlabSize, kGen1SlabSize);
    if (!res.ok()) return false;
    char* guest_base = static_cast<char*>(res.value());

    Gen1Slab ns;
    ns.guest_base = guest_base;
    ns.size = kGen1SlabSize;

    if (pool.use_memfd) {
#if defined(SYS_memfd_create)
      int fd = static_cast<int>(
          ::syscall(SYS_memfd_create, "llvmvm_jit_slab", MFD_CLOEXEC));
      if (fd >= 0) {
        if (::ftruncate(fd, static_cast<off_t>(kGen1SlabSize)) == 0) {
          void* rw = mapSlabWriter(fd);
          if (rw != MAP_FAILED) {
            void* guest = ::mmap(guest_base, kGen1SlabSize, pool.guest_prot,
                                 MAP_SHARED | MAP_FIXED, fd, 0);
            if (guest == guest_base) {
              ns.rw_alias = static_cast<char*>(rw);
              ns.is_shared_memfd = true;
              // A huge page is allocated whole, so only use them once this process has shown that
              // it links enough code to fill slabs. Most forked children don't.
              if (hugepages_ && pool.filled_one) {
                (void)::madvise(rw, kGen1SlabSize, MADV_HUGEPAGE);
                (void)::madvise(guest_base, kGen1SlabSize, MADV_HUGEPAGE);
              }
            } else {
              ::munmap(rw, kGen1SlabSize);
            }
          }
        }
        ::close(fd);  // The guest and writer mappings outlive the descriptor.
      }
#endif
      if (!ns.is_shared_memfd) {
        (void)arena_->freeJitPages(guest_base, kGen1SlabSize);
        return false;
      }
    } else {
      ns.rw_alias = guest_base;
      ns.is_shared_memfd = false;
    }

    size_t off = llvm::alignTo(static_cast<size_t>(0), align);
    if (off + size > ns.size) {
      sealSlabWriter(ns);
      (void)arena_->freeJitPages(guest_base, kGen1SlabSize);
      return false;
    }
    ns.offset = off + size;
    if (ns.is_shared_memfd && refs_out) {
      ns.active_writers = 1;
      refs_out->push_back({static_cast<uint8_t>(pool_idx),
                           static_cast<uint32_t>(pool.slabs.size())});
    }
    *guest_out = ns.guest_base + off;
    *work_out = ns.rw_alias + off;
    pool.slabs.push_back(ns);
    return true;
  }

  VMArena* arena_ = nullptr;
  const bool hugepages_;
  size_t page_size_ = 4096;

  mutable std::mutex slab_mu_;
  Gen1SlabPool slab_pools_[3];
  uint32_t* wipe_sentinel_ = nullptr;
  int32_t slab_creator_pid_ = 0;
  bool slab_disabled_ = false;

  std::mutex pm_mu_;
  char* pm_base_ = nullptr;
  char* pm_rw_alias_ = nullptr;
  size_t pm_size_ = 0;
  size_t pm_next_offset_ = 0;
  int32_t pm_creator_pid_ = 0;
};

// ============================================================================
// Function symbol helpers for SymbolRegistry
// ============================================================================

bool isExecutable(const llvm::jitlink::Section& s) {
  return (static_cast<unsigned>(s.getMemProt()) &
          static_cast<unsigned>(llvm::orc::MemProt::Exec)) != 0;
}

// Assembly labels have no size. Bound them by their block; SymbolRegistry trims overlaps.
uint64_t functionSize(const llvm::jitlink::Symbol& s) {
  return s.getSize() ? s.getSize() : s.getBlock().getSize() - s.getOffset();
}

// Relocations refer to local functions through their section's unnamed symbol, so JITLink prunes
// the named symbol as unused while keeping the code. Move the name to the symbol that survives.
void nameAnonymousFunctions(llvm::ArrayRef<llvm::jitlink::Symbol*> local_functions,
                            llvm::ArrayRef<llvm::jitlink::Symbol*> section_symbols) {
  if (local_functions.empty() || section_symbols.empty()) return;
  llvm::SmallDenseMap<const llvm::jitlink::Block*, llvm::jitlink::Symbol*, 32> by_block;
  for (auto* f : local_functions) {
    if (f->getOffset() == 0) by_block.try_emplace(&f->getBlock(), f);
  }
  for (auto* s : section_symbols) {
    auto it = by_block.find(&s->getBlock());
    if (it != by_block.end()) s->setName(it->second->getName());
  }
}

// Thread-local opt-in used strictly around top-level warmset preload Step 5
// WeaklyReferencedSymbol lookups (never JITLink relocation lookups, which reset it
// to false) so ManifestDefGenerator omits excluded dirty symbols cleanly instead of
// failing and bisecting the entire preload batch.
bool& allowOmitExcludedWeakFlag() {
  thread_local bool flag = false;
  return flag;
}

bool allowOmitExcludedWeakOnThread() { return allowOmitExcludedWeakFlag(); }

struct ScopedOmitExcludedWeak {
  bool prev;
  explicit ScopedOmitExcludedWeak(bool enable) : prev(allowOmitExcludedWeakFlag()) {
    allowOmitExcludedWeakFlag() = enable;
  }
  ~ScopedOmitExcludedWeak() { allowOmitExcludedWeakFlag() = prev; }
  ScopedOmitExcludedWeak(const ScopedOmitExcludedWeak&) = delete;
  ScopedOmitExcludedWeak& operator=(const ScopedOmitExcludedWeak&) = delete;
};

// ============================================================================
// CoalescedLinkGraphLayer (single SymbolDependenceGroup per LinkGraph)
// ============================================================================
// LLVM 23's stock LinkGraphLinkingLayer emits one SymbolDependenceGroup per
// defined Block, and WaitingOnGraph::hoistDeps() performs an O(|SNs| * |Defs|)
// scan over all SuperNodes and definition elements during simplify()/emit().
// Because every LinkGraph here is allocated, fixed up, and finalized atomically,
// emitting a single coalesced SymbolDependenceGroup per LinkGraph (or none when
// all external dependencies are already Ready) eliminates the per-block
// quadratic blowup while preserving exact transitive readiness guarantees and
// full LinkGraphLinkingLayer::Plugin / ResourceTracker compatibility.
class CoalescedLinkGraphLayer final : public llvm::orc::LinkGraphLayer,
                                      public llvm::orc::ResourceManager {
 public:
  using Plugin = llvm::orc::LinkGraphLinkingLayer::Plugin;

  explicit CoalescedLinkGraphLayer(llvm::orc::ExecutionSession& es)
      : LinkGraphLayer(es),
        mem_mgr_(es.getExecutorProcessControl().getMemMgr()) {
    es.registerResourceManager(*this);
  }

  ~CoalescedLinkGraphLayer() override {
    getExecutionSession().deregisterResourceManager(*this);
  }

  CoalescedLinkGraphLayer& addPlugin(std::shared_ptr<Plugin> p) {
    std::lock_guard<std::mutex> lock(mu_);
    plugins_.push_back(std::move(p));
    return *this;
  }

  // Supplies plugins with the object file behind a LinkGraph (needed by the GDB JIT plugin).
  using InputObjectFn = std::function<llvm::MemoryBufferRef(llvm::StringRef graph_name)>;
  void setInputObjectProvider(InputObjectFn fn) { input_object_ = std::move(fn); }

  void emit(std::unique_ptr<llvm::orc::MaterializationResponsibility> mr,
            std::unique_ptr<llvm::jitlink::LinkGraph> g) override {
    auto ctx = std::make_unique<JITLinkCtx>(*this, std::move(mr));
    ctx->notifyMaterializing(
        *g, input_object_ ? input_object_(g->getName()) : llvm::MemoryBufferRef());
    llvm::jitlink::link(std::move(g), std::move(ctx));
  }

  llvm::Error handleRemoveResources(llvm::orc::JITDylib& jd,
                                    llvm::orc::ResourceKey k) override {
    std::vector<std::shared_ptr<Plugin>> plugins_copy;
    {
      std::lock_guard<std::mutex> lock(mu_);
      plugins_copy = plugins_;
    }
    llvm::Error err = llvm::Error::success();
    for (auto& p : plugins_copy) {
      err = llvm::joinErrors(std::move(err), p->notifyRemovingResources(jd, k));
    }
    if (err) return err;

    std::vector<llvm::jitlink::JITLinkMemoryManager::FinalizedAlloc> to_remove;
    getExecutionSession().runSessionLocked([&]() {
      auto it = allocs_.find(k);
      if (it != allocs_.end()) {
        std::swap(to_remove, it->second);
        allocs_.erase(it);
      }
    });
    if (to_remove.empty()) return llvm::Error::success();
    return mem_mgr_.deallocate(std::move(to_remove));
  }

  void handleTransferResources(llvm::orc::JITDylib& jd,
                               llvm::orc::ResourceKey dst_k,
                               llvm::orc::ResourceKey src_k) override {
    auto it = allocs_.find(src_k);
    if (it != allocs_.end()) {
      auto& dst = allocs_[dst_k];
      auto& src = allocs_[src_k];
      dst.reserve(dst.size() + src.size());
      for (auto& a : src) dst.push_back(std::move(a));
      allocs_.erase(src_k);
    }
    std::vector<std::shared_ptr<Plugin>> plugins_copy;
    {
      std::lock_guard<std::mutex> lock(mu_);
      plugins_copy = plugins_;
    }
    for (auto& p : plugins_copy) {
      p->notifyTransferringResources(jd, dst_k, src_k);
    }
  }

 private:
  class JITLinkCtx final : public llvm::jitlink::JITLinkContext {
   public:
    JITLinkCtx(CoalescedLinkGraphLayer& layer,
               std::unique_ptr<llvm::orc::MaterializationResponsibility> mr)
        : JITLinkContext(&mr->getTargetJITDylib()),
          layer_(layer),
          mr_(std::move(mr)) {
      std::lock_guard<std::mutex> lock(layer_.mu_);
      plugins_ = layer_.plugins_;
    }

    llvm::jitlink::JITLinkMemoryManager& getMemoryManager() override {
      return layer_.mem_mgr_;
    }

    void notifyMaterializing(llvm::jitlink::LinkGraph& g, llvm::MemoryBufferRef object) {
      for (auto& p : plugins_) {
        p->notifyMaterializing(*mr_, g, *this, object);
      }
    }

    void notifyFailed(llvm::Error err) override {
      for (auto& p : plugins_) {
        err = llvm::joinErrors(std::move(err), p->notifyFailed(*mr_));
      }
      layer_.getExecutionSession().reportError(std::move(err));
      mr_->failMaterialization();
    }

    void lookup(const LookupMap& symbols,
                std::unique_ptr<llvm::jitlink::JITLinkAsyncLookupContinuation>
                    lc) override {
      llvm::orc::JITDylibSearchOrder link_order;
      mr_->getTargetJITDylib().withLinkOrderDo(
          [&](const llvm::orc::JITDylibSearchOrder& lo) { link_order = lo; });

      llvm::orc::SymbolLookupSet lookup_set;
      for (const auto& [sym, flags] : symbols) {
        auto orc_flags =
            (flags == llvm::jitlink::SymbolLookupFlags::WeaklyReferencedSymbol)
                ? llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol
                : llvm::orc::SymbolLookupFlags::RequiredSymbol;
        lookup_set.add(sym, orc_flags);
      }

      // Never treat JITLink relocation lookups as omittable warmset preload lookups;
      // omitting a weak-undef relocation would silently bind it to nullptr.
      ScopedOmitExcludedWeak reset_omit(false);

      auto on_resolve =
          [cont = std::move(lc)](
              llvm::Expected<llvm::orc::SymbolMap> res) mutable {
            if (!res) {
              cont->run(res.takeError());
            } else {
              llvm::jitlink::AsyncLookupResult lr;
              lr.insert_range(*res);
              cont->run(std::move(lr));
            }
          };

      layer_.getExecutionSession().lookup(
          llvm::orc::LookupKind::Static, link_order, std::move(lookup_set),
          llvm::orc::SymbolState::Resolved, std::move(on_resolve),
          [this](const llvm::orc::SymbolDependenceMap& deps) {
            std::lock_guard<std::mutex> lock(deps_mu_);
            for (const auto& [dep_jd, syms] : deps) {
              auto& dst = collected_deps_[dep_jd];
              for (const auto& s : syms) dst.insert(s);
            }
          });
    }

    llvm::Error notifyResolved(llvm::jitlink::LinkGraph& g) override {
      llvm::orc::SymbolMap resolved;
      const auto& mr_syms = mr_->getSymbols();
      resolved.reserve(mr_syms.size());
      for (auto* sym : g.defined_symbols()) {
        if (sym->getScope() < llvm::jitlink::Scope::SideEffectsOnly) {
          resolved[sym->getName()] = {
              sym->getAddress(),
              LinkGraphLayer::getJITSymbolFlagsForSymbol(*sym)};
        }
      }
      for (auto* sym : g.absolute_symbols()) {
        if (sym->getScope() < llvm::jitlink::Scope::SideEffectsOnly) {
          resolved[sym->getName()] = {
              sym->getAddress(),
              LinkGraphLayer::getJITSymbolFlagsForSymbol(*sym)};
        }
      }
      return mr_->notifyResolved(std::move(resolved));
    }

    void notifyFinalized(
        llvm::jitlink::JITLinkMemoryManager::FinalizedAlloc fa) override {
      llvm::Error err = llvm::Error::success();
      for (auto& p : plugins_) {
        err = llvm::joinErrors(std::move(err), p->notifyEmitted(*mr_));
      }
      if (err) {
        if (fa) {
          err = llvm::joinErrors(std::move(err),
                                 layer_.mem_mgr_.deallocate(std::move(fa)));
        }
        layer_.getExecutionSession().reportError(std::move(err));
        mr_->failMaterialization();
        return;
      }
      if (fa) {
        if (auto rerr = layer_.recordFinalizedAlloc(*mr_, std::move(fa))) {
          layer_.getExecutionSession().reportError(std::move(rerr));
          mr_->failMaterialization();
          return;
        }
      }

      llvm::orc::SymbolDependenceMap deps;
      {
        std::lock_guard<std::mutex> lock(deps_mu_);
        deps = std::move(collected_deps_);
      }
      const auto& mr_syms = mr_->getSymbols();
      auto& target_jd = mr_->getTargetJITDylib();
      llvm::SmallVector<llvm::orc::JITDylib*, 4> empty_jds;
      for (auto& [dep_jd, dep_syms] : deps) {
        if (dep_jd == &target_jd) {
          llvm::SmallVector<llvm::orc::SymbolStringPtr, 8> self_syms;
          for (const auto& dep : dep_syms) {
            if (mr_syms.count(dep)) self_syms.push_back(dep);
          }
          for (const auto& s : self_syms) dep_syms.erase(s);
        }
        if (dep_syms.empty()) empty_jds.push_back(dep_jd);
      }
      for (auto* jd : empty_jds) deps.erase(jd);

      llvm::Error emit_err = llvm::Error::success();
      if (deps.empty() || mr_syms.empty()) {
        emit_err = mr_->notifyEmitted({});
      } else {
        llvm::orc::SymbolDependenceGroup sdg;
        sdg.Symbols.reserve(mr_syms.size());
        for (const auto& [sym, _] : mr_syms) sdg.Symbols.insert(sym);
        sdg.Dependencies = std::move(deps);
        emit_err = mr_->notifyEmitted(sdg);
      }
      if (emit_err) {
        layer_.getExecutionSession().reportError(std::move(emit_err));
      }
    }

    llvm::jitlink::LinkGraphPassFunction getMarkLivePass(
        const llvm::Triple&) const override {
      return [this](llvm::jitlink::LinkGraph& g) -> llvm::Error {
        const auto& mr_syms = mr_->getSymbols();
        llvm::SmallVector<llvm::jitlink::Symbol*, 16> local_functions;
        llvm::SmallVector<llvm::jitlink::Symbol*, 16> section_symbols;
        for (auto* sym : g.defined_symbols()) {
          if (sym->hasName()) {
            if (mr_syms.count(sym->getName())) {
              sym->setLive(true);
            } else if (sym->getScope() == llvm::jitlink::Scope::Local &&
                       isExecutable(sym->getBlock().getSection())) {
              local_functions.push_back(sym);
            }
          } else if (sym->getOffset() == 0 && isExecutable(sym->getBlock().getSection())) {
            section_symbols.push_back(sym);
          }
        }
        nameAnonymousFunctions(local_functions, section_symbols);
        return llvm::Error::success();
      };
    }

    llvm::Error modifyPassConfig(
        llvm::jitlink::LinkGraph& g,
        llvm::jitlink::PassConfiguration& config) override {
      for (auto& p : plugins_) {
        p->modifyPassConfig(*mr_, g, config);
      }
      return llvm::Error::success();
    }

   private:
    CoalescedLinkGraphLayer& layer_;
    std::vector<std::shared_ptr<Plugin>> plugins_;
    std::unique_ptr<llvm::orc::MaterializationResponsibility> mr_;
    std::mutex deps_mu_;
    llvm::orc::SymbolDependenceMap collected_deps_;
  };

  llvm::Error recordFinalizedAlloc(
      llvm::orc::MaterializationResponsibility& mr,
      llvm::jitlink::JITLinkMemoryManager::FinalizedAlloc fa) {
    auto err = mr.withResourceKeyDo([&](llvm::orc::ResourceKey k) {
      allocs_[k].push_back(std::move(fa));
    });
    if (err) {
      err = llvm::joinErrors(std::move(err), mem_mgr_.deallocate(std::move(fa)));
    }
    return err;
  }

  llvm::jitlink::JITLinkMemoryManager& mem_mgr_;
  InputObjectFn input_object_;
  std::mutex mu_;
  std::vector<std::shared_ptr<Plugin>> plugins_;
  llvm::DenseMap<llvm::orc::ResourceKey,
                 std::vector<llvm::jitlink::JITLinkMemoryManager::FinalizedAlloc>>
      allocs_;
};

// ============================================================================
// Compilation Output for a Single Bitcode Module (Thread-Safe, Lock-Free)
// ============================================================================
struct CompiledBitcodeObject {
  std::unique_ptr<llvm::MemoryBuffer> object_buffer;
  hotswap::ModuleMetadataExtract metadata;
  ir::RewriteResult rewrite;
  bool from_cache = false;
  bool already_normalized = false;
  bool metadata_deferred = false;
  std::string cache_key;
  std::string source_file;
  uint32_t symbol_count = 0;
};

// One way of generating code for a module. Each tier has its own ObjectCache entry.
struct CodegenTier {
  uint8_t opt_level = 0;
  bool post_link = false;

  std::string cacheTag() const {
    return post_link ? std::string(kPostLinkOptTag) : std::to_string(opt_level);
  }
};

inline constexpr CodegenTier kPostLinkTier{/*opt_level=*/2, /*post_link=*/true};

struct AtomicTierCounts {
  std::atomic<uint64_t> post_link{0}, o1{0}, o0{0}, other{0};

  void add(CodegenTier tier) {
    auto& n = tier.post_link ? post_link : tier.opt_level == 1 ? o1 : tier.opt_level == 0 ? o0 : other;
    n.fetch_add(1, std::memory_order_relaxed);
  }
  CodegenTierCounts load() const {
    return {post_link.load(std::memory_order_relaxed), o1.load(std::memory_order_relaxed),
            o0.load(std::memory_order_relaxed), other.load(std::memory_order_relaxed)};
  }
};

Result<std::unique_ptr<llvm::TargetMachine>> createTargetMachine(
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
  return tm;
}

void setModuleTarget(llvm::Module& M, const llvm::TargetMachine& tm) {
  M.setDataLayout(tm.createDataLayout());
  if (M.getTargetTriple().empty()) {
    M.setTargetTriple(tm.getTargetTriple());
  }
}

// ThinLTO bitcode only went through the pre-link pipeline. Runs the passes that it leaves to
// the link step, such as vectorization and unrolling.
Error runPostLinkOptimizations(llvm::Module& M,
                               const std::string& target_triple,
                               const std::string& target_cpu) {
  auto tm_res = createTargetMachine(target_triple, target_cpu, kPostLinkTier.opt_level,
                                    /*use_emulated_tls=*/true);
  if (!tm_res.ok()) return tm_res.error();
  llvm::TargetMachine& tm = *tm_res.value();
  setModuleTarget(M, tm);

  // The manifest may have picked this module's copy of an inline function for the whole
  // program, so GlobalDCE must not drop it just because this module no longer needs it.
  for (llvm::GlobalValue& gv : M.global_values()) {
    if (gv.hasLinkOnceLinkage()) {
      gv.setLinkage(llvm::GlobalValue::getWeakLinkage(gv.hasLinkOnceODRLinkage()));
    }
  }

  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;
  llvm::PipelineTuningOptions pto;
  pto.SLPVectorization = true;  // Clang's default at O2, but not PassBuilder's.
  llvm::PassBuilder pb(&tm, pto);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  pb.buildModuleOptimizationPipeline(llvm::OptimizationLevel::O2,
                                     llvm::ThinOrFullLTOPhase::ThinLTOPostLink)
      .run(M, mam);
  return Error::success();
}

Result<std::unique_ptr<llvm::MemoryBuffer>> emitObjectFromModule(
    llvm::Module& M,
    const std::string& target_triple,
    const std::string& target_cpu,
    uint8_t codegen_opt_level,
    bool use_emulated_tls) {
  auto tm_res =
      createTargetMachine(target_triple, target_cpu, codegen_opt_level, use_emulated_tls);
  if (!tm_res.ok()) return tm_res.error();
  llvm::TargetMachine* tm = tm_res.value().get();
  setModuleTarget(M, *tm);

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

PreloadedFileStamp PreloadedFileStamp::read(std::string path) {
  PreloadedFileStamp stamp;
  struct stat st{};
  if (::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
    stamp.mtime_sec = st.st_mtim.tv_sec;
    stamp.mtime_nsec = st.st_mtim.tv_nsec;
    stamp.size = st.st_size;
  }
  stamp.path = std::move(path);
  return stamp;
}

// ============================================================================
// JITEngine::Impl
// ============================================================================
struct JITEngine::Impl {
  struct ProfileCounters {
    std::atomic<uint64_t> cache_stat_ns{0};
    std::atomic<uint64_t> cache_lookup_ns{0};
    std::atomic<uint64_t> compile_cold_ns{0};
    std::atomic<uint64_t> normalize_ns{0};
    std::atomic<uint64_t> linkgraph_ns{0};
    std::atomic<uint64_t> meta_reg_ns{0};
    std::atomic<uint64_t> claim_wait_ns{0};
    std::atomic<uint64_t> claim_work_ns{0};
    std::atomic<uint64_t> obj_add_ns{0};
    std::atomic<uint64_t> resolve_lazy_ns{0};
    std::atomic<uint64_t> lookup_orc_ns{0};
    std::atomic<uint64_t> trygen_ns{0};
    std::atomic<uint64_t> notify_emitted_ns{0};
    std::atomic<uint64_t> meta_bind_ns{0};
    std::atomic<uint64_t> hydrate_ns{0};
    std::atomic<uint64_t> hydrate_count{0};
    std::atomic<uint64_t> swap_total_ns{0};
    std::atomic<uint64_t> stale_rehash_count{0};
  };

  static constexpr uint8_t kSymClaimed = 1u << 0;
  static constexpr uint8_t kSymLazyStub = 1u << 1;
  static constexpr uint8_t kSymHasCanonTarget = 1u << 2;
  static constexpr uint8_t kSymBodyClaimed = 1u << 3;
  static constexpr uint32_t kNoAliasBody = UINT32_MAX;

  // Unified symbol table entry replacing separate claimed_symbols_, lazy_stubbed_canonicals_,
  // and canon_to_body_sym_ maps. Gen-1 body symbols `<canon>$llvmvm_v1` share `<canon>`'s
  // key via kSymBodyClaimed, and `alias_body_idx` is populated only when body != canon+"$llvmvm_v1".
  // Entries are never erased so StringRef keys stay valid for JITEngine's lifetime.
  struct SymEntry {
    ModuleId module_id = kInvalidModuleId;
    uint32_t alias_body_idx = kNoAliasBody;
    uint8_t flags = 0;
  };

  struct DeferredFnBinding {
    llvm::StringRef name;  // Points into sym_table_ (stable forever).
    void* target_addr = nullptr;
    SlotId slot = kInvalidSlotId;
    Tier tier = Tier::Tier1Jit;
  };

  struct DeferredGlobalBinding {
    llvm::orc::SymbolStringPtr name;  // Shared with SymbolStringPool (zero copy).
    void* addr = nullptr;
    Tier tier = Tier::Tier1Jit;
  };

  struct DeferredMetaInfo {
    std::string source_file;
    std::string cache_key;
    uint32_t symbol_count = 0;
    std::optional<hotswap::ModuleMetadataExtract> inline_extract;
  };

  struct PendingDeferredMeta {
    std::string canonical_mod_id;
    std::string source_file;
    std::string cache_key;
    uint32_t symbol_count = 0;
    std::optional<hotswap::ModuleMetadataExtract> inline_extract;
    std::vector<DeferredFnBinding> fn_bindings;
    std::vector<DeferredGlobalBinding> global_bindings;
    bool hydrating = false;
  };

  struct PreparedSwapObject {
    std::string mod_id;
    GenerationId new_generation = 2;
    hotswap::ModuleMetadataExtract metadata;
    ir::RewriteResult rewrite;
    std::unique_ptr<llvm::MemoryBuffer> object_buffer;
  };

  struct GraphLinkContext;

  struct LinkedSwapHandle {
    std::string mod_id;
    GenerationId new_generation = 2;
    hotswap::ModuleMetadataExtract metadata;
    ir::RewriteResult rewrite;
    std::shared_ptr<GraphLinkContext> graph_ctx;
    std::unordered_map<std::string, std::string> body_remap;
    llvm::orc::SymbolLookupSet probe_set;
    std::vector<std::string> newly_claimed;
    hotswap::GenerationResourceHandle handle = hotswap::kInvalidResourceHandle;
  };

  struct GraphLinkContext {
    std::unique_ptr<llvm::MemoryBuffer> backing_buffer;
    std::string graph_name;
    std::string module_id;
    ModuleId manifest_module_id = kInvalidModuleId;
    GenerationId generation = 1;
    bool is_native_elf = false;
    struct PreboundTrampoline {
      llvm::StringRef canon_name;  // Points into sym_table_ (stable forever).
      std::string body_name;
      SlotId slot = kInvalidSlotId;
      void* stub_addr = nullptr;
    };
    std::vector<PreboundTrampoline> trampoline_bindings;

    // SymbolRegistry table for this graph's code, and the swap resource that owns it.
    SymbolRegistry::TableId symbol_table = 0;
    uint64_t symbol_resource = 0;

    // Optional capture for live hotswap (generation >= 2).
    bool capture_for_swap = false;
    std::unordered_map<std::string, void*> captured_symbols;
    std::vector<hotswap::CodeRange> captured_code_ranges;
    size_t captured_bytes = 0;

    struct PendingSlotUpdate {
      llvm::StringRef canon_name;  // Points into sym_table_ (stable forever).
      SlotId slot = kInvalidSlotId;
      void* stub_addr = nullptr;
      void* target_addr = nullptr;
      Tier tier = Tier::Tier1Jit;
    };
    struct PendingMetaGlobal {
      llvm::orc::SymbolStringPtr name;  // Shared with SymbolStringPool (zero copy).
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
    // Any symbol this module's LinkGraph defines in guest_jd_. Looking it up to Ready emits
    // the whole graph. Null if every exported symbol lost to another module.
    llvm::orc::SymbolStringPtr probe_sym;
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
            // Collect function ranges for the SymbolRegistry in the same pass.
            uint64_t code_start = UINT64_MAX;
            uint64_t code_end = 0;
            for (const auto& r : ctx->captured_code_ranges) {
              code_start = std::min<uint64_t>(code_start, r.start);
              code_end = std::max<uint64_t>(code_end, r.end);
            }
            const bool has_code = code_start < code_end && code_end - code_start <= UINT32_MAX;
            std::vector<SymbolRegistry::Symbol> functions;

            llvm::DenseMap<llvm::StringRef, void*> defined_addrs;
            defined_addrs.reserve(ctx->trampoline_bindings.size() + 64);
            const bool collect_globals =
                (ctx->generation == 1 && !ctx->capture_for_swap && owner_->metadata_);
            const Tier global_tier =
                ctx->is_native_elf ? Tier::NativeElf : Tier::Tier1Jit;
            for (auto* Sym : LG.defined_symbols()) {
              if (!Sym->hasName() || (*Sym->getName()).empty()) continue;
              const auto& sptr = Sym->getName();
              llvm::StringRef sname(*sptr);
              void* addr = Sym->getAddress().toPtr<void*>();
              defined_addrs[sname] = addr;
              if (has_code && isExecutable(Sym->getBlock().getSection())) {
                functions.push_back(
                    {sptr, static_cast<uint32_t>(Sym->getAddress().getValue() - code_start),
                     static_cast<uint32_t>(functionSize(*Sym))});
              }
              if (ctx->capture_for_swap) {
                ctx->captured_symbols[sname.str()] = addr;
              } else if (collect_globals && !sname.contains("$llvmvm_v")) {
                ctx->pending_meta_globals.push_back({sptr, addr, global_tier});
              }
            }

            if (has_code) {
              owner_->registerCodeSymbols(*ctx, code_start, code_end, std::move(functions));
            }

            // Gen 1: prepare TrampolineTable dispatch updates & MetadataStore bindings,
            // but DO NOT publish them into TrampolineTable until notifyEmitted() runs
            // AFTER InFlightAlloc::finalize() has published executable code pages!
            if (ctx->generation == 1 && !ctx->capture_for_swap) {
              ctx->pending_slot_updates.reserve(ctx->trampoline_bindings.size());
              const bool check_tier0 =
                  owner_->tier0_provider_ &&
                  (owner_->cfg_.tier_policy != TierPolicy::Tier1Only ||
                   !owner_->cfg_.interpret_filter_regex.empty());
              for (const auto& tb : ctx->trampoline_bindings) {
                auto bit = defined_addrs.find(tb.body_name);
                if (bit == defined_addrs.end()) continue;
                void* body_addr = bit->second;

                std::string_view canon_sv(tb.canon_name.data(), tb.canon_name.size());
                SlotId slot = tb.slot;
                void* stub_addr = tb.stub_addr;
                if (slot == kInvalidSlotId) {
                  auto slot_opt = owner_->trampolines_->lookupSlot(canon_sv);
                  if (!slot_opt) continue;
                  slot = *slot_opt;
                  stub_addr = owner_->trampolines_->getStubAddr(slot);
                }

                void* target_addr = body_addr;
                Tier tier = Tier::Tier1Jit;
                if (check_tier0) {
                  if (void* t0 = owner_->tier0_provider_(canon_sv, ctx->module_id)) {
                    target_addr = t0;
                    tier = Tier::Tier0Interp;
                  }
                }

                ctx->pending_slot_updates.push_back(
                    {tb.canon_name, slot, stub_addr, target_addr, tier});
              }
            }

            return llvm::Error::success();
          });
    }

    llvm::Error notifyEmitted(
        llvm::orc::MaterializationResponsibility& MR) override {
      ScopedProfileNs prof_total(owner_->profile_enabled_,
                                 owner_->prof_.notify_emitted_ns);
      std::shared_ptr<GraphLinkContext> ctx;
      std::vector<GraphLinkContext::PendingMetaGlobal> meta_globals;
      std::vector<GraphLinkContext::PendingSlotUpdate> meta_fns;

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
            // BEFORE ExecutionSession::OL_notifyEmitted(MR, SymbolDependenceGroup).
            // Transitive dependencies may still be in linkPhase2/linkPhase3, so never
            // upgrade TrampolineTable slots from lazy_stub here: each slot is upgraded
            // inside resolveLazySlot(slot_id) after lookupAll(body_sym) returns Ready!
            meta_fns = std::move(ctx->pending_slot_updates);
            ctx->pending_slot_updates.clear();
          }
          owner_->inflight_buffers_.erase(it);
        }
      }

      if (ctx) {
        // Fallback only if lazy stubs were unavailable (slot == nullptr); never bypass
        // lazy_stub before SymbolState::Ready!
        for (auto& mf : meta_fns) {
          void* cur = owner_->trampolines_->getTarget(mf.slot);
          if (cur == nullptr) {
            owner_->trampolines_->casTarget(mf.slot, nullptr, mf.target_addr);
          }
          void* live_target = owner_->trampolines_->getTarget(mf.slot);
          if (live_target && !owner_->trampolines_->isLazyStub(live_target)) {
            mf.target_addr = live_target;
          }
        }

        if (owner_->metadata_ && (!meta_fns.empty() || !meta_globals.empty())) {
          ScopedProfileNs prof_bind(owner_->profile_enabled_,
                                    owner_->prof_.meta_bind_ns);
          bool stashed = false;
          if (ctx->generation == 1 && !ctx->capture_for_swap &&
              !ctx->is_native_elf &&
              owner_->deferred_meta_modules_.load(std::memory_order_acquire) > 0) {
            std::lock_guard<std::mutex> dlock(owner_->deferred_meta_mu_);
            auto dit = owner_->deferred_meta_.find(ctx->module_id);
            if (dit != owner_->deferred_meta_.end()) {
              if (!meta_fns.empty()) {
                auto& fb = dit->second.fn_bindings;
                fb.reserve(fb.size() + meta_fns.size());
                for (const auto& mf : meta_fns) {
                  fb.push_back({mf.canon_name, mf.target_addr, mf.slot, mf.tier});
                }
              }
              if (!meta_globals.empty()) {
                auto& gb = dit->second.global_bindings;
                gb.reserve(gb.size() + meta_globals.size());
                for (auto& g : meta_globals) {
                  gb.push_back({std::move(g.name), g.addr, g.tier});
                }
              }
              stashed = true;
            }
          }
          if (!stashed) {
            for (const auto& mf : meta_fns) {
              std::string_view sv(mf.canon_name.data(), mf.canon_name.size());
              owner_->metadata_->updateSymbolBinding(
                  sv, mf.slot, mf.stub_addr, mf.target_addr, mf.tier, 1);
            }
            for (const auto& g : meta_globals) {
              std::string_view sv((*g.name).data(), (*g.name).size());
              owner_->metadata_->updateSymbolBinding(
                  sv, kInvalidSlotId, g.addr, g.addr, g.tier, 1);
              if (sv.starts_with("__emutls_v.")) {
                owner_->metadata_->updateSymbolBinding(
                    sv.substr(11), kInvalidSlotId, g.addr, g.addr, g.tier, 1);
              }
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
          owner_->symbols_->remove(it->second->symbol_table);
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
      ScopedProfileNs prof_tg(owner_->profile_enabled_, owner_->prof_.trygen_ns);
      struct PendingLazy {
        llvm::orc::SymbolStringPtr sym;
        ModuleId module_id;
      };
      struct PendingAbs {
        llvm::orc::SymbolStringPtr sym;
        void* addr;
      };

      std::vector<PendingLazy> pending_lazy;
      std::vector<PendingAbs> pending_abs;
      std::vector<ModuleId> mods_to_materialize;
      std::unordered_set<ModuleId> queued_mods;
      std::vector<std::string> custom_secs_needed;
      std::vector<llvm::orc::SymbolStringPtr> demand_resolved_syms;
      const bool fence_on = owner_->has_excluded_dirty_.load(std::memory_order_acquire);
      const bool omit_excluded_weak = fence_on && allowOmitExcludedWeakOnThread();
      auto makeExcludedErr = [&](ModuleId mid, const char* kind, std::string_view sym) {
        std::string cid;
        if (owner_->manifest_ && owner_->manifest_->isOpen()) {
          if (auto d = owner_->manifest_->getModule(mid)) cid = d->canonical_id;
        }
        return llvm::make_error<llvm::StringError>(
            std::string("ManifestDefGenerator: ") + kind +
                " '" + (cid.empty() ? std::to_string(mid) : cid) +
                "' excluded by dirty fence (symbol '" + std::string(sym) + "')",
            llvm::inconvertibleErrorCode());
      };

      for (const auto& [sym_name_ptr, lookup_flags] : LookupSet) {
        std::string_view name(*sym_name_ptr);
        owner_->symbols_resolved_.fetch_add(1, std::memory_order_relaxed);

        // 1. Built-in RuntimeShims (emutls, dlsym/RTLD_NEXT, __cxa_atexit, __dso_handle, etc.)
        if (owner_->shims_) {
          if (auto shim_addr = owner_->shims_->lookupRuntimeShim(name)) {
            pending_abs.push_back({sym_name_ptr, *shim_addr});
            continue;
          }
        }

        // 2. EmulatedTLS control/template lookup (`__emutls_v.<orig>` / `__emutls_t.<orig>`)
        if (name.starts_with("__emutls_v.") || name.starts_with("__emutls_t.")) {
          std::string_view orig = name.substr(11);
          if (name.starts_with("__emutls_v.")) {
            if (void* ctrl = RuntimeShims::lookupSharedNativeTlsEmuControl(orig)) {
              pending_abs.push_back({sym_name_ptr, ctrl});
              continue;
            }
          }
          if (owner_->manifest_ && owner_->manifest_->isOpen()) {
            if (auto res = owner_->manifest_->lookupSymbol(orig)) {
              if (!owner_->isModuleAlreadyLoaded(res->module_id)) {
                if (owner_->isModuleExcluded(res->module_id)) {
                  if (omit_excluded_weak &&
                      lookup_flags == llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol) {
                    continue;
                  }
                  return makeExcludedErr(res->module_id, "module", name);
                }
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
                if (!owner_->isModuleNativeElf(res->module_id)) {
                  pending_lazy.push_back({sym_name_ptr, res->module_id});
                  continue;
                }
              }

              if (owner_->isModuleExcluded(res->module_id)) {
                if (omit_excluded_weak &&
                    lookup_flags == llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol) {
                  continue;
                }
                return makeExcludedErr(res->module_id, "module", name);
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

        // 3b. On-demand canonical trampoline stubs for already-loaded bitcode functions
        //     (including local `mod::fn` ctors/address-taken functions and cross-TU aliases
        //     whose canonical stubs were omitted from the defining LinkGraph's exports).
        if (name.find("$llvmvm_v") == std::string_view::npos) {
          ModuleId loaded_mid = kInvalidModuleId;
          if (owner_->findDeferredCanonStub(name, &loaded_mid)) {
            pending_lazy.push_back({sym_name_ptr, loaded_mid});
            continue;
          }
        }

        // 4. Custom ELF section boundaries (`__start_<sec>` / `__stop_<sec>`)
        if (name.starts_with("__start_") || name.starts_with("__stop_")) {
          std::string sec_name(name.starts_with("__start_") ? name.substr(8)
                                                            : name.substr(7));
          bool has_sec = false;
          bool sec_excluded = false;
          if (owner_->manifest_ && owner_->manifest_->isOpen()) {
            auto sec_mods = owner_->manifest_->getCustomSectionModules(sec_name);
            if (!sec_mods.empty()) {
              has_sec = true;
              for (ModuleId mid : sec_mods) {
                if (!owner_->isModuleAlreadyLoaded(mid) && owner_->isModuleExcluded(mid)) {
                  if (omit_excluded_weak &&
                      lookup_flags == llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol) {
                    sec_excluded = true;
                    break;
                  }
                  return makeExcludedErr(mid, "custom section module", name);
                }
              }
              if (!sec_excluded) {
                for (ModuleId mid : sec_mods) {
                  if (!owner_->isModuleAlreadyLoaded(mid) && queued_mods.insert(mid).second) {
                    mods_to_materialize.push_back(mid);
                  }
                }
              }
            }
          }
          if (sec_excluded) continue;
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
            pending_abs.push_back({sym_name_ptr, ext_addr});
            continue;
          }
        }

        // 6. Weakly referenced undefined symbols (e.g. __gmon_start__, _ITM_*):
        //    Leave omitted so JITLink resolves them cleanly to nullptr (0) without
        //    polluting JITDylib in case a later module strongly defines them.
        if (lookup_flags == llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol) {
          continue;
        }

        // 7. The symbol may be new in an object file that is out of date and not recompiled yet.
        //    Skip while the build-overlap dirty fence is active to avoid racing the parallel build.
        if (!fence_on && owner_->demand_compiler_ &&
            owner_->demand_compiler_->hasDirtyObjects()) {
          auto defining_mods = owner_->demand_compiler_->tryResolveUnresolved(name);
          if (!defining_mods.ok()) {
            return llvm::make_error<llvm::StringError>(
                "ManifestDefGenerator: " + defining_mods.error().message,
                llvm::inconvertibleErrorCode());
          }
          if (!defining_mods.value().empty()) demand_resolved_syms.push_back(sym_name_ptr);
          for (ModuleId mid : defining_mods.value()) {
            if (!owner_->isModuleAlreadyLoaded(mid) && queued_mods.insert(mid).second) {
              mods_to_materialize.push_back(mid);
            }
          }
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
      // Loaded modules don't export canonical function stubs themselves (see 3b).
      for (const auto& sym : demand_resolved_syms) {
        ModuleId mid = kInvalidModuleId;
        if (owner_->findDeferredCanonStub(*sym, &mid)) pending_lazy.push_back({sym, mid});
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
            pending_abs.push_back({start_sym, bounds->first});
          }
          if (lookupSetHas(stop_sym)) {
            pending_abs.push_back({stop_sym, bounds->second});
          }
        }
      }

      // Atomically deduplicate against claimed_symbols_, allocate lazy stubs only for
      // still-unclaimed functions, and define into guest_jd_ while holding sym_claim_mu_
      // so concurrent addPreparedLinkGraph() / tryToGenerate() calls can never collide!
      if (!pending_lazy.empty() || !pending_abs.empty()) {
        llvm::orc::SymbolMap abs_syms;
        std::vector<llvm::orc::SymbolStringPtr> newly_claimed;
        std::vector<llvm::orc::SymbolStringPtr> newly_lazy;

        std::lock_guard<std::mutex> lock(owner_->sym_claim_mu_);
        for (const auto& pl : pending_lazy) {
          llvm::StringRef sref(*pl.sym);
          if (owner_->isSymClaimedLocked(sref)) continue;
          void* stub_addr = owner_->createOrGetLazyFunctionStubLocked(
              std::string_view(sref.data(), sref.size()), pl.module_id);
          if (!stub_addr) continue;
          owner_->claimSymLocked(sref);
          owner_->markLazyStubLocked(sref);
          newly_claimed.push_back(pl.sym);
          newly_lazy.push_back(pl.sym);
          abs_syms[pl.sym] = llvm::orc::ExecutorSymbolDef(
              llvm::orc::ExecutorAddr::fromPtr(stub_addr),
              llvm::JITSymbolFlags::Exported);
        }

        for (const auto& pa : pending_abs) {
          llvm::StringRef sref(*pa.sym);
          if (!owner_->claimSymLocked(sref)) continue;
          newly_claimed.push_back(pa.sym);
          abs_syms[pa.sym] = llvm::orc::ExecutorSymbolDef(
              llvm::orc::ExecutorAddr::fromPtr(pa.addr),
              llvm::JITSymbolFlags::Exported);
        }

        if (!abs_syms.empty()) {
          if (auto err = JD.define(
                  llvm::orc::absoluteSymbols(std::move(abs_syms)))) {
            for (const auto& s : newly_claimed) {
              owner_->unclaimSymLocked(*s);
            }
            for (const auto& s : newly_lazy) {
              owner_->unmarkLazyStubLocked(*s);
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

  std::optional<SymbolRegistry::StubTarget> stubTarget(SlotId slot) {
    ForkReadGuard fork_guard(fork_mu_);
    SymbolRegistry::StubTarget target;
    ModuleId module_id = kInvalidModuleId;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      if (slot >= lazy_slots_.size() || lazy_slots_[slot].canonical_name.empty()) {
        return std::nullopt;
      }
      target.symbol = lazy_slots_[slot].canonical_name.str();
      module_id = lazy_slots_[slot].module_id;
    }
    if (manifest_ && module_id != kInvalidModuleId) {
      if (auto desc = manifest_->getModule(module_id)) {
        target.module = std::move(desc->canonical_id);
      }
    }
    return target;
  }

  // Makes the graph's functions resolvable by address. `syms` offsets are relative to `start`.
  // Runs after relocation, when addresses are final, and before the code can execute.
  void registerCodeSymbols(GraphLinkContext& ctx, uint64_t start, uint64_t end,
                           std::vector<SymbolRegistry::Symbol> syms) {
    ctx.symbol_table = symbols_->add(ctx.module_id, ctx.generation, start, end, std::move(syms),
                                     ctx.symbol_resource);
  }

  static bool isRegularFile(const std::string& path) {
    if (path.empty()) return false;
    struct stat st{};
    return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
  }

  std::string resolveModulePath(const index::ModuleDescriptor& desc) const {
    std::filesystem::path p(desc.file_path);
    if (p.is_absolute() || !manifest_ || !manifest_->isOpen()) {
      return desc.file_path;
    }
    std::string_view base = manifest_->baseDir();
    if (base.empty()) return desc.file_path;
    return (std::filesystem::path(base) / p).string();
  }

  // Canonical absolute path of the base source file under manifest baseDir()
  // (for thin archives, this is the member `.o` path).
  std::string baseModuleSourceFile(const index::ModuleDescriptor& desc) const {
    std::string path = resolveModulePath(desc);
    if ((desc.flags & index::kModFlagIsArchiveMember) &&
        (desc.flags & index::kModFlagIsThinArchive)) {
      std::filesystem::path mp(desc.member_name);
      if (!mp.is_absolute()) {
        mp = std::filesystem::path(path).parent_path() / mp;
      }
      path = mp.string();
    }
    std::error_code ec;
    auto absolute = std::filesystem::absolute(path, ec);
    return ec ? path : absolute.lexically_normal().string();
  }

  // Candidate path in `obj_overlay_dir` mirroring `desc`'s relative path under baseDir().
  std::string overlayPathForBase(const std::string& abs_base_source) const {
    if (abs_overlay_dir_.empty() || abs_base_dir_.empty() || abs_base_source.empty()) {
      return {};
    }
    std::string rel = util::makeRelativeIfUnder(abs_base_dir_, abs_base_source);
    if (rel.empty() || rel == "." || rel[0] == '/' || rel.starts_with("..")) {
      return {};
    }
    return (std::filesystem::path(abs_overlay_dir_) / rel).lexically_normal().string();
  }

  std::string overlayPathForModule(const index::ModuleDescriptor& desc) const {
    if (abs_overlay_dir_.empty()) return {};
    return overlayPathForBase(baseModuleSourceFile(desc));
  }

  bool hasOverlayFile(const index::ModuleDescriptor& desc) const {
    if (abs_overlay_dir_.empty()) return false;
    return isRegularFile(overlayPathForModule(desc));
  }

  bool isModuleAlreadyLoaded(ModuleId mid) const {
    std::lock_guard<std::mutex> lock(mod_mu_);
    auto it = mod_states_.find(mid);
    return it != mod_states_.end() && it->second.state == ModLoadState::Loaded;
  }

  bool isModuleNativeElf(ModuleId mid) const {
    if (mod_kind_cache_ && mid < mod_kind_cache_size_) {
      uint8_t v = mod_kind_cache_[mid].load(std::memory_order_relaxed);
      if (v != 0) return v == 2;
      if (manifest_ && manifest_->isOpen()) {
        auto desc_opt = manifest_->getModule(mid);
        if (desc_opt) {
          uint8_t kind =
              (desc_opt->kind == index::ManifestModuleKind::NativeElf) ? 2 : 1;
          mod_kind_cache_[mid].store(kind, std::memory_order_relaxed);
          return kind == 2;
        }
      }
      return true;
    }
    if (manifest_ && manifest_->isOpen()) {
      auto desc_opt = manifest_->getModule(mid);
      return !desc_opt || desc_opt->kind == index::ManifestModuleKind::NativeElf;
    }
    return true;
  }

  static bool splitV1BodySuffix(llvm::StringRef name, llvm::StringRef* base_out) {
    if (name.size() > 10 && name.ends_with("$llvmvm_v1")) {
      *base_out = name.drop_back(10);
      return true;
    }
    return false;
  }

  // Caller MUST hold `sym_claim_mu_`.
  bool isSymClaimedLocked(llvm::StringRef name) const {
    llvm::StringRef base;
    if (splitV1BodySuffix(name, &base)) {
      auto it = sym_table_.find(base);
      return it != sym_table_.end() && (it->second.flags & kSymBodyClaimed) != 0;
    }
    auto it = sym_table_.find(name);
    return it != sym_table_.end() && (it->second.flags & kSymClaimed) != 0;
  }

  bool claimSymLocked(llvm::StringRef name) {
    llvm::StringRef base;
    if (splitV1BodySuffix(name, &base)) {
      auto& e = sym_table_[base];
      if (e.flags & kSymBodyClaimed) return false;
      e.flags |= kSymBodyClaimed;
      return true;
    }
    auto& e = sym_table_[name];
    if (e.flags & kSymClaimed) return false;
    e.flags |= kSymClaimed;
    return true;
  }

  void unclaimSymLocked(llvm::StringRef name) {
    llvm::StringRef base;
    if (splitV1BodySuffix(name, &base)) {
      auto it = sym_table_.find(base);
      if (it != sym_table_.end()) it->second.flags &= ~kSymBodyClaimed;
      return;
    }
    auto it = sym_table_.find(name);
    if (it != sym_table_.end()) it->second.flags &= ~kSymClaimed;
  }

  bool isLazyStubLocked(llvm::StringRef canon) const {
    auto it = sym_table_.find(canon);
    return it != sym_table_.end() && (it->second.flags & kSymLazyStub) != 0;
  }

  void markLazyStubLocked(llvm::StringRef canon) {
    sym_table_[canon].flags |= kSymLazyStub;
  }

  void unmarkLazyStubLocked(llvm::StringRef canon) {
    auto it = sym_table_.find(canon);
    if (it != sym_table_.end()) it->second.flags &= ~kSymLazyStub;
  }

  llvm::StringRef setCanonTargetLocked(llvm::StringRef canon,
                                       llvm::StringRef body,
                                       ModuleId mid,
                                       bool overwrite) {
    auto [it, _] = sym_table_.try_emplace(canon);
    auto& e = it->second;
    if (overwrite || (e.flags & kSymHasCanonTarget) == 0) {
      e.flags |= kSymHasCanonTarget;
      e.module_id = mid;
      if (body.size() == canon.size() + 10 && body.starts_with(canon) &&
          body.ends_with("$llvmvm_v1")) {
        e.alias_body_idx = kNoAliasBody;
      } else {
        e.alias_body_idx = static_cast<uint32_t>(alias_bodies_.size());
        alias_bodies_.emplace_back(body.data(), body.size());
      }
    }
    return it->getKey();
  }

  llvm::StringRef internSymKeyLocked(llvm::StringRef canon) {
    return sym_table_.try_emplace(canon).first->getKey();
  }

  std::string getCanonBodyLocked(llvm::StringRef canon) const {
    auto it = sym_table_.find(canon);
    if (it != sym_table_.end() && (it->second.flags & kSymHasCanonTarget) &&
        it->second.alias_body_idx != kNoAliasBody) {
      return alias_bodies_[it->second.alias_body_idx];
    }
    return makeVersionedBodyName(std::string_view(canon.data(), canon.size()), 1);
  }

  bool isSymbolClaimed(std::string_view name) const {
    std::lock_guard<std::mutex> lock(sym_claim_mu_);
    return isSymClaimedLocked(llvm::StringRef(name.data(), name.size()));
  }

  bool findDeferredCanonStub(std::string_view name, ModuleId* mid_out) const {
    std::lock_guard<std::mutex> lock(sym_claim_mu_);
    llvm::StringRef sref(name.data(), name.size());
    auto it = sym_table_.find(sref);
    if (it == sym_table_.end()) return false;
    if ((it->second.flags & kSymClaimed) != 0) return false;
    if ((it->second.flags & kSymHasCanonTarget) == 0) return false;
    if (mid_out) *mid_out = it->second.module_id;
    return true;
  }

  llvm::Expected<llvm::orc::ExecutorSymbolDef> lookupAll(
      std::string_view name) {
    std::lock_guard<std::recursive_mutex> orc_lock(orc_lookup_mu_);
    return es_->lookup(
        llvm::orc::JITDylibSearchOrder{
            {guest_jd_, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
        es_->intern(name));
  }

  Result<std::unique_ptr<llvm::MemoryBuffer>> readModuleRawBytes(
      const index::ModuleDescriptor& desc) const {
    if (demand_compiler_) {
      if (auto fresh = demand_compiler_->ensureFresh(desc); !fresh.ok()) return fresh.error();
    }
    // Check isolated object overlay first (applies to both direct .o and thin-archive .o).
    if (!abs_overlay_dir_.empty()) {
      std::string ov_path = overlayPathForModule(desc);
      if (isRegularFile(ov_path)) {
        auto ov_buf = llvm::MemoryBuffer::getFile(ov_path);
        if (!ov_buf) {
          return Error::make(ErrorCode::IOError,
                             "Failed to read overlay module file '" + ov_path +
                                 "': " + ov_buf.getError().message());
        }
        return std::move(*ov_buf);
      }
    }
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

  static std::string formatTierCounts(const AtomicTierCounts& counts) {
    const CodegenTierCounts c = counts.load();
    return "postlink:" + std::to_string(c.post_link) + ",O1:" + std::to_string(c.o1) +
           ",O0:" + std::to_string(c.o0) + ",other:" + std::to_string(c.other);
  }

  void dumpProfile(const char* tag) const {
    if (!profile_enabled_) return;
    auto ms = [](const std::atomic<uint64_t>& v) {
      return static_cast<double>(v.load(std::memory_order_relaxed)) / 1e6;
    };
    std::fprintf(
        stderr,
        "[llvmvm:prof pid=%d %s] bc=%llu nat=%llu hit=%llu miss=%llu stale=%llu "
        "def_mod=%zu hyd=%llu | stat=%.1fms lookup=%.1fms cold=%.1fms norm=%.1fms "
        "lg=%.1fms mreg=%.1fms cwait=%.1fms cwork=%.1fms add=%.1fms lazy=%.1fms "
        "orc=%.1fms trygen=%.1fms emit=%.1fms mbind=%.1fms hyd=%.1fms swap=%.1fms | "
        "hits=%s compiled=%s stub_copies=%u\n",
        static_cast<int>(::getpid()), tag,
        static_cast<unsigned long long>(bitcode_modules_loaded_.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(native_elf_modules_loaded_.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(cache_hits_.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(cache_misses_.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(prof_.stale_rehash_count.load(std::memory_order_relaxed)),
        deferred_meta_modules_.load(std::memory_order_relaxed),
        static_cast<unsigned long long>(prof_.hydrate_count.load(std::memory_order_relaxed)),
        ms(prof_.cache_stat_ns), ms(prof_.cache_lookup_ns), ms(prof_.compile_cold_ns),
        ms(prof_.normalize_ns), ms(prof_.linkgraph_ns), ms(prof_.meta_reg_ns),
        ms(prof_.claim_wait_ns), ms(prof_.claim_work_ns), ms(prof_.obj_add_ns),
        ms(prof_.resolve_lazy_ns), ms(prof_.lookup_orc_ns), ms(prof_.trygen_ns),
        ms(prof_.notify_emitted_ns),
        ms(prof_.meta_bind_ns), ms(prof_.hydrate_ns), ms(prof_.swap_total_ns),
        formatTierCounts(tier_hits_).c_str(), formatTierCounts(tier_compiles_).c_str(),
        trampolines_ ? trampolines_->forkCopyCount() : 0);
    if (std::strcmp(tag, "exit") == 0) {
      struct mallinfo2 mi = ::mallinfo2();
      size_t arena_used = arena_ ? arena_->jitBytesUsed() : 0;
      size_t sym_n = 0, sym_str = 0, alias_n = 0, alias_str = 0;
      {
        std::lock_guard<std::mutex> lock(sym_claim_mu_);
        sym_n = sym_table_.size();
        for (const auto& kv : sym_table_) sym_str += kv.getKey().size();
        alias_n = alias_bodies_.size();
        for (const auto& s : alias_bodies_) alias_str += s.size();
      }
      size_t ls_n = 0;
      {
        std::lock_guard<std::mutex> lock(lazy_mu_);
        ls_n = lazy_slots_.size();
      }
      size_t dm_n = 0, dm_fbind = 0, dm_gbind = 0, dm_str = 0;
      {
        std::lock_guard<std::mutex> lock(deferred_meta_mu_);
        dm_n = deferred_meta_.size();
        for (const auto& [k, v] : deferred_meta_) {
          dm_str += k.size() + v.source_file.size() + v.cache_key.size();
          dm_fbind += v.fn_bindings.size();
          dm_gbind += v.global_bindings.size();
        }
      }
      size_t slab_cnt = 0, slab_used = 0, slab_res = 0;
      if (mem_mgr_) mem_mgr_->getSlabStats(slab_cnt, slab_used, slab_res);
      std::fprintf(
          stderr,
          "[llvmvm:mem pid=%d] malloc(uord=%.1fMB ford=%.1fMB hblk=%.1fMB) "
          "arena=%.1fMB slabs=%zu(used=%.1fMB res=%.1fMB) | "
          "syms=%zu(str=%.1fMB) aliases=%zu(str=%.1fMB) "
          "lslots=%zu defmeta=%zu(fn=%zu glob=%zu str=%.1fMB)\n",
          static_cast<int>(::getpid()),
          mi.uordblks / 1048576.0, mi.fordblks / 1048576.0, mi.hblkhd / 1048576.0,
          arena_used / 1048576.0, slab_cnt, slab_used / 1048576.0,
          slab_res / 1048576.0, sym_n, sym_str / 1048576.0, alias_n,
          alias_str / 1048576.0, ls_n, dm_n, dm_fbind, dm_gbind,
          dm_str / 1048576.0);
    }
  }

  void maybeDumpProfile(uint64_t loaded_bc) const {
    if (!profile_enabled_) return;
    if (loaded_bc == 1000 || loaded_bc == 2000 || loaded_bc == 5000 ||
        loaded_bc == 10000 || loaded_bc == 15000 || loaded_bc == 20000) {
      dumpProfile("milestone");
    }
  }

  void notifyDeferredCounts() {
    std::lock_guard<std::mutex> cblock(deferred_cb_mu_);
    if (deferred_count_cb_) {
      deferred_count_cb_(deferred_meta_modules_.load(std::memory_order_acquire),
                         deferred_meta_symbols_.load(std::memory_order_acquire));
    }
  }

  void replayAndFinishHydration(const std::string& mod_id,
                                std::optional<hotswap::ModuleMetadataExtract> ext_opt) {
    if (metadata_ && ext_opt) {
      metadata_->registerModule(*ext_opt);
    }
    // Drain and replay any bindings stashed before or during deserialization/registration
    // while keeping the entry marked `hydrating = true`, guaranteeing registerModule()
    // strictly happens-before every updateSymbolBinding() call!
    while (true) {
      std::vector<DeferredFnBinding> fn_batch;
      std::vector<DeferredGlobalBinding> glob_batch;
      bool done = false;
      {
        std::lock_guard<std::mutex> lock(deferred_meta_mu_);
        auto it = deferred_meta_.find(mod_id);
        if (it == deferred_meta_.end()) return;
        if (!it->second.fn_bindings.empty() || !it->second.global_bindings.empty()) {
          fn_batch = std::move(it->second.fn_bindings);
          it->second.fn_bindings.clear();
          glob_batch = std::move(it->second.global_bindings);
          it->second.global_bindings.clear();
        } else {
          const uint32_t sym_count = it->second.symbol_count;
          deferred_meta_.erase(it);
          deferred_meta_modules_.fetch_sub(1, std::memory_order_acq_rel);
          deferred_meta_symbols_.fetch_sub(sym_count, std::memory_order_acq_rel);
          deferred_meta_cv_.notify_all();
          done = true;
        }
      }
      if (done) {
        prof_.hydrate_count.fetch_add(1, std::memory_order_relaxed);
        notifyDeferredCounts();
        return;
      }
      if (metadata_) {
        for (const auto& b : fn_batch) {
          void* stub_addr = (b.slot != kInvalidSlotId)
                                ? trampolines_->getStubAddr(b.slot)
                                : b.target_addr;
          std::string_view sv(b.name.data(), b.name.size());
          metadata_->updateSymbolBinding(
              sv, b.slot, stub_addr, b.target_addr, b.tier, 1);
        }
        for (const auto& g : glob_batch) {
          std::string_view sv((*g.name).data(), (*g.name).size());
          metadata_->updateSymbolBinding(
              sv, kInvalidSlotId, g.addr, g.addr, g.tier, 1);
          if (sv.starts_with("__emutls_v.")) {
            metadata_->updateSymbolBinding(
                sv.substr(11), kInvalidSlotId, g.addr, g.addr, g.tier, 1);
          }
        }
      }
    }
  }

  void hydrateMatchedKeys(const std::vector<std::string>& candidate_keys) {
    if (candidate_keys.empty() || !metadata_) return;
    ScopedProfileNs prof_hyd(profile_enabled_, prof_.hydrate_ns);

    struct HydrationJob {
      std::string mod_id;
      std::string cache_key;
      std::optional<hotswap::ModuleMetadataExtract> extract;
    };

    while (true) {
      std::vector<HydrationJob> jobs;
      bool saw_in_progress = false;
      {
        std::unique_lock<std::mutex> lock(deferred_meta_mu_);
        for (const auto& key : candidate_keys) {
          auto it = deferred_meta_.find(key);
          if (it == deferred_meta_.end()) continue;
          if (it->second.hydrating) {
            saw_in_progress = true;
            continue;
          }
          it->second.hydrating = true;
          HydrationJob job;
          job.mod_id = key;
          job.cache_key = it->second.cache_key;
          if (it->second.inline_extract) {
            job.extract = std::move(it->second.inline_extract);
            it->second.inline_extract.reset();
          }
          jobs.push_back(std::move(job));
        }
        if (jobs.empty()) {
          if (!saw_in_progress) return;
          deferred_meta_cv_.wait(lock);
          continue;
        }
      }

      // Deserialize `.meta` sidecars in parallel when hydrating a batch (respecting
      // single-threaded mode for Zygote safety, and joining all threads before returning).
      std::vector<size_t> disk_indices;
      for (size_t i = 0; i < jobs.size(); ++i) {
        if (!jobs[i].extract && !jobs[i].cache_key.empty() && cache_) {
          disk_indices.push_back(i);
        }
      }
      if (!disk_indices.empty()) {
        uint32_t num_threads = cfg_.compile_threads;
        if (num_threads == 0) {
          unsigned hw = std::thread::hardware_concurrency();
          num_threads = std::min<uint32_t>(16, hw ? hw : 4);
        }
        num_threads = std::min<uint32_t>(
            num_threads, static_cast<uint32_t>(disk_indices.size()));
        if (num_threads > 1 && disk_indices.size() >= 4) {
          std::atomic<size_t> next{0};
          std::vector<std::thread> threads;
          threads.reserve(num_threads);
          for (uint32_t t = 0; t < num_threads; ++t) {
            threads.emplace_back([&]() {
              while (true) {
                size_t k = next.fetch_add(1, std::memory_order_relaxed);
                if (k >= disk_indices.size()) break;
                auto& job = jobs[disk_indices[k]];
                job.extract = cache_->lookupMetadataOnly(job.cache_key);
              }
            });
          }
          for (auto& th : threads) th.join();
        } else {
          for (size_t idx : disk_indices) {
            jobs[idx].extract = cache_->lookupMetadataOnly(jobs[idx].cache_key);
          }
        }
      }

      for (auto& job : jobs) {
        replayAndFinishHydration(job.mod_id, std::move(job.extract));
      }
      if (!saw_in_progress) return;
    }
  }

  void hydrateAllMetadata() {
    if (deferred_meta_modules_.load(std::memory_order_acquire) == 0 || !metadata_) {
      return;
    }
    while (true) {
      std::vector<std::string> all_keys;
      {
        std::lock_guard<std::mutex> lock(deferred_meta_mu_);
        if (deferred_meta_.empty()) return;
        all_keys.reserve(deferred_meta_.size());
        for (const auto& [k, _] : deferred_meta_) {
          all_keys.push_back(k);
        }
      }
      hydrateMatchedKeys(all_keys);
    }
  }

  void hydrateModuleMetadata(std::string_view module_or_source) {
    if (deferred_meta_modules_.load(std::memory_order_acquire) == 0 || !metadata_) {
      return;
    }
    if (module_or_source.empty()) {
      hydrateAllMetadata();
      return;
    }

    std::string manifest_sym_mod_id;
    if (manifest_ && manifest_->isOpen()) {
      if (auto sres = manifest_->lookupSymbol(module_or_source)) {
        if (auto desc = manifest_->getModule(sres->module_id)) {
          manifest_sym_mod_id = desc->canonical_id;
        }
      }
    }

    const std::string_view hint_norm = stripLeadingDotSlashes(module_or_source);
    const bool hint_has_hash = (module_or_source.find('#') != std::string_view::npos);
    std::vector<std::string> matched;
    {
      std::lock_guard<std::mutex> lock(deferred_meta_mu_);
      if (deferred_meta_.empty()) return;
      // O(1) fast path when caller supplies an exact canonical module ID.
      std::string exact_key(module_or_source);
      if (deferred_meta_.count(exact_key)) {
        matched.push_back(std::move(exact_key));
      }
      if (!manifest_sym_mod_id.empty() && manifest_sym_mod_id != module_or_source &&
          deferred_meta_.count(manifest_sym_mod_id)) {
        matched.push_back(manifest_sym_mod_id);
      }
      if (matched.empty()) {
        for (const auto& [k, entry] : deferred_meta_) {
          if (matchesDeferredHint(k, entry.source_file, module_or_source, hint_norm,
                                  hint_has_hash, manifest_sym_mod_id)) {
            matched.push_back(k);
          }
        }
      }
    }
    if (!matched.empty()) {
      hydrateMatchedKeys(matched);
    }
  }

  // File whose contents `desc` is currently read from (overlay if present, else base).
  std::string moduleSourceFile(const index::ModuleDescriptor& desc) const {
    std::string base_path = baseModuleSourceFile(desc);
    if (!abs_overlay_dir_.empty()) {
      std::string ov = overlayPathForBase(base_path);
      if (isRegularFile(ov)) return ov;
    }
    return base_path;
  }

  // Checks that the on-disk `.o` / `.a` / thin-archive member predates the manifest
  // (using `<` so even modifications within the same coarse filesystem timer tick force
  // a fresh read & SHA-256 verification instead of serving a stale cached `.o`).
  // Always returns false when an overlay file exists, because the manifest SHA-256 belongs
  // to the base object rather than the overlay.
  bool isManifestShaFresh(const index::ModuleDescriptor& desc) const {
    if (hasOverlayFile(desc)) return false;
    if (demand_compiler_ && demand_compiler_->isDirty(desc)) return false;
    if (manifest_mtime_ns_ <= 0) return true;
    ScopedProfileNs prof_stat(profile_enabled_, prof_.cache_stat_ns);
    const int64_t file_mtime_ns = getFileMtimeNs(baseModuleSourceFile(desc));
    if (file_mtime_ns < 0) return true;
    if (file_mtime_ns < manifest_mtime_ns_) return true;
    prof_.stale_rehash_count.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  std::optional<CompiledBitcodeObject> tryLookupCache(
      const std::string& cache_key) {
    if (!cache_ || !cache_->isEnabled() || cache_key.empty()) return std::nullopt;
    ScopedProfileNs prof_lookup(profile_enabled_, prof_.cache_lookup_ns);
    if (lazy_meta_enabled_) {
      if (auto hit = cache_->lookupFast(cache_key)) {
        cache_hits_.fetch_add(1, std::memory_order_relaxed);
        CompiledBitcodeObject out;
        out.object_buffer = std::move(hit->object_buffer);
        out.rewrite.trampoline_bindings = std::move(hit->trampoline_bindings);
        out.rewrite.ctors = std::move(hit->ctors);
        out.from_cache = true;
        out.metadata_deferred = true;
        out.cache_key = cache_key;
        out.source_file = std::move(hit->source_file);
        out.symbol_count = hit->symbol_count;
        return out;
      }
      return std::nullopt;
    }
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

  std::string cacheKey(const std::string& bc_sha,
                       uint32_t sub_module_index,
                       CodegenTier tier) const {
    return ObjectCache::computeKeyForTag(bc_sha, sub_module_index, target_cpu_, tier.cacheTag());
  }

  // Returns the best code the cache has for this bitcode (see `lookup_tiers_`).
  std::optional<CompiledBitcodeObject> tryLookupCacheForSha(const std::string& bc_sha,
                                                            uint32_t sub_module_index) {
    if (!cache_ || !cache_->isEnabled()) return std::nullopt;
    for (CodegenTier tier : lookup_tiers_) {
      if (auto hit = tryLookupCache(cacheKey(bc_sha, sub_module_index, tier))) {
        tier_hits_.add(tier);
        return hit;
      }
    }
    return std::nullopt;
  }

  // True if the manifest recorded the hash of the bytes that loading `desc` would read.
  bool hasUsableManifestSha(const index::ModuleDescriptor& desc) const {
    return desc.content_sha256_hex.find_first_not_of('0') != std::string::npos &&
           isManifestShaFresh(desc);
  }

  // Fast synchronous warm-cache check using manifest content_sha256_hex (zero thread churn!).
  std::optional<CompiledBitcodeObject> tryLoadCachedBitcodeFast(
      const index::ModuleDescriptor& desc) {
    if (!cache_ || !cache_->isEnabled()) return std::nullopt;
    if (!hasUsableManifestSha(desc)) return std::nullopt;
    return tryLookupCacheForSha(desc.content_sha256_hex, desc.sub_module_index);
  }

  // Thread-safe compilation of a single bitcode ModuleDescriptor (checks ObjectCache first,
  // compiles with private LLVMContext + TargetMachine on miss, stores into ObjectCache).
  Result<CompiledBitcodeObject> compileOrLoadCachedBitcode(
      const index::ModuleDescriptor& desc) {
    // 1. Fast warm-cache path if manifest recorded a fresh content_sha256_hex.
    std::string bc_sha;
    if (cache_ && cache_->isEnabled() && hasUsableManifestSha(desc)) {
      bc_sha = desc.content_sha256_hex;
      if (auto hit = tryLookupCacheForSha(bc_sha, desc.sub_module_index)) {
        return std::move(*hit);
      }
    }

    // 2. Read raw bytes from disk/archive.
    auto raw_res = readModuleRawBytes(desc);
    if (!raw_res.ok()) return raw_res.error();
    auto raw_buf = std::move(raw_res.value());

    // Compute real SHA256 if manifest didn't have one, had placeholder zeros, or was stale.
    if (bc_sha.empty()) {
      bc_sha = hashBuffer(*raw_buf);
      if (auto hit = tryLookupCacheForSha(bc_sha, desc.sub_module_index)) {
        return std::move(*hit);
      }
    }

    cache_misses_.fetch_add(1, std::memory_order_relaxed);
    return compileBitcode(desc, *raw_buf, bc_sha, CodegenTier{cold_opt_level_});
  }

  static std::string hashBuffer(const llvm::MemoryBuffer& buf) {
    return llvm::toHex(
        llvm::SHA256::hash(llvm::ArrayRef<uint8_t>(
            reinterpret_cast<const uint8_t*>(buf.getBufferStart()), buf.getBufferSize())),
        /*LowerCase=*/true);
  }

  // Compiles one module at `tier` and stores the result in the ObjectCache. Thread-safe.
  Result<CompiledBitcodeObject> compileBitcode(const index::ModuleDescriptor& desc,
                                               const llvm::MemoryBuffer& raw_buf,
                                               const std::string& bc_sha,
                                               CodegenTier tier) {
    ScopedProfileNs prof_cold(profile_enabled_, prof_.compile_cold_ns);

    // 3. Parse bitcode into a private LLVMContext.
    llvm::LLVMContext ctx;
    auto loaded_res = ir::BitcodeLoader::loadSubModuleFromMemory(
        raw_buf.getMemBufferRef(), desc.sub_module_index, ctx, desc.canonical_id);
    if (!loaded_res.ok()) return loaded_res.error();
    llvm::Module& M = *loaded_res.value().module;

    // 4. Optimize first, so the metadata describes the code that is emitted. The passes in
    //    step 5 rename symbols, so extract the metadata before those.
    if (tier.post_link) {
      if (auto err = ir::runLowerLTOIntrinsicsPass(M); err) return err;
      if (auto err = runPostLinkOptimizations(M, target_triple_, target_cpu_); err) return err;
    }
    hotswap::ModuleMetadataExtract meta =
        ir::extractModuleMetadata(M, desc.canonical_id, bc_sha);

    // 5. Run preparation passes: LowerLTOIntrinsics -> TLSModel -> HotswapRewrite.
    if (!tier.post_link) {
      if (auto err = ir::runLowerLTOIntrinsicsPass(M); err) return err;
    }
    if (auto err = ir::runTLSModelPass(M, native_elf_tls_symbols_); err) return err;

    ir::HotswapPassOptions hopts;
    hopts.module_id = desc.canonical_id;
    hopts.generation = 1;
    hopts.rewrite_calls_through_trampolines = true;
    auto rewrite_res = ir::runHotswapRewritePass(M, hopts);
    if (!rewrite_res.ok()) return rewrite_res.error();

    meta.trampoline_bindings = rewrite_res.value().trampoline_bindings;
    meta.ctors = rewrite_res.value().ctors;

    // 6. Emit address-independent PIC ELF .o using private TargetMachine, then normalize
    //    before caching so subsequent warm loads are already normalized.
    //    LLVM's x86 FastISel (CodeGenOptLevel::None) can miscompile invoke/landingpad
    //    unwinding across lazy stubs; promote exception-using modules to at least O1.
    if (tier.opt_level == 0 && moduleUsesExceptions(M)) tier.opt_level = 1;
    auto obj_res = emitObjectFromModule(M, target_triple_, target_cpu_,
                                        tier.opt_level,
                                        /*use_emulated_tls=*/true);
    if (!obj_res.ok()) return obj_res.error();

    auto norm_res = ir::BitcodeLoader::normalizeElfBuffer(std::move(obj_res.value()));
    if (!norm_res.ok()) return norm_res.error();
    auto norm_buf = std::move(norm_res.value());
    tier_compiles_.add(tier);

    // 7. Store into persistent lock-free ObjectCache (.meta + .o).
    std::string cache_key;
    bool stored_in_cache = false;
    if (cache_ && cache_->isEnabled()) {
      cache_key = cacheKey(bc_sha, desc.sub_module_index, tier);
      auto serr = cache_->store(cache_key, norm_buf->getBufferStart(),
                                norm_buf->getBufferSize(), meta);
      stored_in_cache = !serr;
    }

    CompiledBitcodeObject out;
    out.object_buffer = std::move(norm_buf);
    out.rewrite = std::move(rewrite_res.value());
    out.from_cache = false;
    out.already_normalized = true;
    if (lazy_meta_enabled_ && stored_in_cache) {
      out.metadata_deferred = true;
      out.cache_key = std::move(cache_key);
      out.source_file = std::move(meta.provenance.source_file);
      out.symbol_count = static_cast<uint32_t>(meta.symbols.size());
    } else {
      out.metadata = std::move(meta);
    }
    return out;
  }

  // Deduplicates weak/losing symbols in a LinkGraph against manifest & already-defined symbols,
  // injects canonical TrampolineTable absolute symbols so looking up `Canon` triggers emission
  // of `G` and auto-wires `Canon$llvmvm_v1` in PostFixupPasses, and submits to ObjectLinkingLayer.
  Error addPreparedLinkGraph(
      ModuleId module_id,
      const std::string& canonical_mod_id,
      std::unique_ptr<llvm::MemoryBuffer> obj_buf,
      bool is_native_elf,
      const std::vector<std::pair<std::string, std::string>>& trampoline_bindings,
      const hotswap::ModuleMetadataExtract* metadata_opt,
      llvm::orc::ResourceTrackerSP rt,
      bool already_normalized = false,
      DeferredMetaInfo* deferred_opt = nullptr) {
    if (!already_normalized) {
      ScopedProfileNs prof_norm(profile_enabled_, prof_.normalize_ns);
      auto norm_res = ir::BitcodeLoader::normalizeElfBuffer(std::move(obj_buf));
      if (!norm_res.ok()) return norm_res.error();
      obj_buf = std::move(norm_res.value());
    }

    // Parse LinkGraph from ELF .o buffer.
    const std::string graph_name =
        canonical_mod_id + "#g1#" +
        std::to_string(graph_seq_.fetch_add(1, std::memory_order_relaxed));
    auto buf_ref = llvm::MemoryBufferRef(obj_buf->getBuffer(), graph_name);
    std::unique_ptr<llvm::jitlink::LinkGraph> G;
    {
      ScopedProfileNs prof_lg(profile_enabled_, prof_.linkgraph_ns);
      auto graph_or_err = llvm::jitlink::createLinkGraphFromObject(
          buf_ref, es_->getSymbolStringPool());
      if (!graph_or_err) {
        return Error::make(ErrorCode::LinkError,
                           "createLinkGraphFromObject failed for '" +
                               canonical_mod_id + "': " +
                               llvmErrToString(graph_or_err.takeError()));
      }
      G = std::move(*graph_or_err);
    }

    // Map body_name -> list of canonical names (multiple when C++ C1/D1 or C aliases
    // share the same versioned body!). Uses StringRef views into `trampoline_bindings`
    // and SmallVector<..., 1> to avoid per-symbol heap allocations.
    llvm::DenseMap<llvm::StringRef, llvm::SmallVector<llvm::StringRef, 1>> body_to_canons;
    body_to_canons.reserve(trampoline_bindings.size() + 8);
    for (const auto& [canon, body] : trampoline_bindings) {
      if (body.empty()) continue;
      body_to_canons[body].push_back(canon);
    }

    // Index existing external symbols in G by StringRef for O(1) flat lookup.
    llvm::DenseMap<llvm::StringRef, llvm::jitlink::Symbol*> ext_by_name;
    ext_by_name.reserve(64);
    for (auto* Sym : G->external_symbols()) {
      if (Sym->hasName() && !(*Sym->getName()).empty()) {
        ext_by_name[*Sym->getName()] = Sym;
      }
    }

    // FR-021 Layer 1 exclusion fence: BEFORE touching metadata, custom sections, symbol
    // claims, or obj_layer_->add, run memoized BFS over the transitive non-function dep
    // closure (vtable/RTTI/global/TLS/custom section/native ELF), INCLUDING non-versioned
    // Weak defined symbols that will be converted into external references via
    // G->makeExternal(*Sym) when they lose to another manifest winner (strict ODR deferral).
    // Skipping here prevents ORC from ever marking clean symbols as Failed, even across 2+ hops!
    if (has_excluded_dirty_.load(std::memory_order_acquire)) {
      std::vector<llvm::StringRef> weak_defs;
      if (module_id != kInvalidModuleId && manifest_ && manifest_->isOpen()) {
        for (auto* Sym : G->defined_symbols()) {
          if (!Sym->hasName() || (*Sym->getName()).empty() ||
              Sym->getScope() == llvm::jitlink::Scope::Local ||
              Sym->getLinkage() != llvm::jitlink::Linkage::Weak) {
            continue;
          }
          const llvm::StringRef sname(*Sym->getName());
          if (sname.starts_with("DW.ref.") || body_to_canons.count(sname)) continue;
          weak_defs.push_back(sname);
        }
      }
      if (auto err = checkTransitiveDirtyExclusion(module_id, canonical_mod_id,
                                                   ext_by_name, weak_defs);
          err) {
        return err;
      }
    }

    // Register (or defer) module metadata before acquiring sym_claim_mu_.
    if (metadata_ && deferred_opt) {
      bool counts_changed = false;
      {
        std::lock_guard<std::mutex> dlock(deferred_meta_mu_);
        auto it = deferred_meta_.find(canonical_mod_id);
        if (it == deferred_meta_.end()) {
          PendingDeferredMeta pending;
          pending.canonical_mod_id = canonical_mod_id;
          pending.source_file = std::move(deferred_opt->source_file);
          pending.cache_key = std::move(deferred_opt->cache_key);
          pending.symbol_count = deferred_opt->symbol_count;
          pending.inline_extract = std::move(deferred_opt->inline_extract);
          deferred_meta_modules_.fetch_add(1, std::memory_order_acq_rel);
          deferred_meta_symbols_.fetch_add(pending.symbol_count,
                                           std::memory_order_acq_rel);
          deferred_meta_.emplace(canonical_mod_id, std::move(pending));
          counts_changed = true;
        }
      }
      if (counts_changed) notifyDeferredCounts();
    } else if (metadata_ && metadata_opt) {
      ScopedProfileNs prof_mreg(profile_enabled_, prof_.meta_reg_ns);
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
          // Compilers usually emit .init_array* without any symbol, and JITLink
          // dead-strips blocks that no live symbol covers.
          for (auto* B : Sec.blocks()) {
            G->addAnonymousSymbol(*B, 0, B->getSize(), false, /*IsLive=*/true);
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

    llvm::orc::SymbolStringPtr probe_sym;
    std::vector<GraphLinkContext::PreboundTrampoline> active_bindings;
    std::vector<llvm::jitlink::Symbol*> defined_snapshot(
        G->defined_symbols().begin(), G->defined_symbols().end());

    // Hold sym_claim_mu_ continuously across symbol deduplication, canonical trampoline
    // binding, GraphLinkContext registration, AND obj_layer_->add(rt, G) so concurrent
    // ManifestDefGenerator::tryToGenerate() and addPreparedLinkGraph() calls can NEVER
    // race with DuplicateDefinition!
    {
      SteadyClock::time_point wait_t0{};
      if (profile_enabled_) wait_t0 = SteadyClock::now();
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      if (profile_enabled_) {
        prof_.claim_wait_ns.fetch_add(elapsedNs(wait_t0), std::memory_order_relaxed);
      }
      ScopedProfileNs prof_cwork(profile_enabled_, prof_.claim_work_ns);
      llvm::DenseSet<llvm::StringRef> won_bodies;
      won_bodies.reserve(trampoline_bindings.size() + 8);
      std::vector<llvm::orc::SymbolStringPtr> newly_claimed;
      newly_claimed.reserve(defined_snapshot.size() + trampoline_bindings.size());

      // 1. Deduplicate defined symbols (handling COMDAT / linkonce_odr / weak collisions)
      //    and promote Scope::Hidden -> Scope::Default on all winning cross-TU symbols
      //    (Chromium builds with -fvisibility=hidden; all guest TUs share guest_jd_).
      for (auto* Sym : defined_snapshot) {
        if (!Sym->hasName() || (*Sym->getName()).empty() ||
            Sym->getScope() == llvm::jitlink::Scope::Local) {
          continue;
        }
        const llvm::orc::SymbolStringPtr& sptr = Sym->getName();
        const llvm::StringRef sname(*sptr);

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
            for (const llvm::StringRef canon : canons) {
              if (auto mres = manifest_->lookupSymbol(
                      std::string_view(canon.data(), canon.size()))) {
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
          for (const llvm::StringRef canon : canons) {
            const bool has_lazy_stub = isLazyStubLocked(canon);
            if (has_lazy_stub || !isSymClaimedLocked(canon)) {
              all_canons_nonlazy_claimed = false;
              break;
            }
          }
          if (loses_to_manifest || isSymClaimedLocked(sname) ||
              all_canons_nonlazy_claimed) {
            // Losing weak/linkonce_odr copy: keep internal to avoid duplicate definition.
            Sym->setScope(llvm::jitlink::Scope::Local);
            continue;
          }
          claimSymLocked(sname);
          newly_claimed.push_back(sptr);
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
        if (isLazyStubLocked(sname)) {
          std::string orig_name(sname.data(), sname.size());
          std::string body = makeVersionedBodyName(orig_name, 1);
          if (!isSymClaimedLocked(body)) {
            auto bptr = G->intern(body);
            Sym->setName(bptr);
            Sym->setScope(llvm::jitlink::Scope::Default);
            Sym->setLive(true);
            claimSymLocked(body);
            newly_claimed.push_back(bptr);
            won_bodies.insert(*bptr);
            llvm::StringRef stable_canon =
                setCanonTargetLocked(orig_name, body, module_id, /*overwrite=*/true);
            active_bindings.push_back(
                {stable_canon, std::move(body), kInvalidSlotId, nullptr});
            continue;
          }
          Sym->setScope(llvm::jitlink::Scope::Local);
          continue;
        }

        // Non-versioned symbol (globals, _ZTV*, _ZTI*, _ZTS*, __emutls_v.*, native ELF funcs).
        bool loses_to_manifest = false;
        if (manifest_ && manifest_->isOpen() && module_id != kInvalidModuleId &&
            Sym->getLinkage() == llvm::jitlink::Linkage::Weak) {
          std::string_view mquery(sname.data(), sname.size());
          if (mquery.starts_with("__emutls_v.") || mquery.starts_with("__emutls_t.")) {
            mquery = mquery.substr(11);
          }
          if (auto mres = manifest_->lookupSymbol(mquery)) {
            if (mres->module_id != module_id) loses_to_manifest = true;
          }
        }
        if (loses_to_manifest || isSymClaimedLocked(sname)) {
          // Redirect all references inside G to the already-winning external symbol!
          if (!ext_by_name.count(sname)) {
            G->makeExternal(*Sym);
            ext_by_name[sname] = Sym;
          } else {
            Sym->setScope(llvm::jitlink::Scope::Local);
          }
          continue;
        }
        claimSymLocked(sname);
        newly_claimed.push_back(sptr);
        if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
          Sym->setScope(llvm::jitlink::Scope::Default);
        }
      }

      // 2. Bind canonical trampoline stubs ONLY for bodies THIS graph won!
      // In pure Tier 1 mode, keep canonical stubs off the defining LinkGraph's exports:
      // - If `canon` is already lazy-stubbed in guest_jd_, bind intra-G refs locally.
      // - If `canon` is referenced intra-G (`ext_by_name`), allocate its slot and bind
      //   locally (Scope::Local) so `guest_jd_` / `WaitingOnGraph` stay compact.
      // - If `canon` is not referenced in G, defer slot allocation until a caller looks
      //   it up via ManifestDefGenerator (step 3b).
      const bool defer_canon_stubs =
          !is_native_elf &&
          cfg_.tier_policy == TierPolicy::Tier1Only &&
          cfg_.interpret_filter_regex.empty();
      for (const auto& [canon, body] : trampoline_bindings) {
        if (body.empty() || canon.empty()) continue;
        if (!won_bodies.count(body)) {
          // Cross-TU alias support (e.g. TU 1 won C2$llvmvm_v1, TU 2 defines alias C1 -> C2):
          // record canon -> body so any lazy stub for C1 resolves to TU 1's winning body!
          if (isSymClaimedLocked(body)) {
            (void)setCanonTargetLocked(canon, body, kInvalidModuleId, /*overwrite=*/false);
          }
          continue;
        }
        llvm::StringRef stable_canon =
            setCanonTargetLocked(canon, body, module_id, /*overwrite=*/true);

        // If `canon` was ALREADY published into guest_jd_ as a lazy function stub,
        // do NOT re-export `canon` in G (would cause DuplicateDefinition!). Instead bind
        // any intra-G external ref locally to StubAddr and add (canon, body) to
        // active_bindings so PostFixupPasses upgrades the lazy slot via casTarget().
        if (isLazyStubLocked(canon)) {
          auto slot_opt = trampolines_->lookupSlot(canon);
          if (!slot_opt) continue;
          SlotId slot = *slot_opt;
          void* stub_addr = trampolines_->getStubAddr(slot);
          active_bindings.push_back({stable_canon, body, slot, stub_addr});

          auto eit = ext_by_name.find(canon);
          if (eit != ext_by_name.end()) {
            // makeAbsolute sets Scope::Local — keeping it Local avoids exporting a dup!
            G->makeAbsolute(*eit->second,
                            llvm::orc::ExecutorAddr::fromPtr(stub_addr));
            ext_by_name.erase(eit);
          }
          continue;
        }

        if (isSymClaimedLocked(canon)) continue;

        auto eit = ext_by_name.find(canon);
        if (defer_canon_stubs) {
          if (eit == ext_by_name.end()) {
            continue;
          }
          if (shims_ && shims_->lookupRuntimeShim(canon)) {
            continue;
          }
          SlotId slot = kInvalidSlotId;
          void* stub_addr = createOrGetLazyFunctionStubLocked(
              canon, module_id, canonical_mod_id, &slot);
          if (stub_addr) {
            active_bindings.push_back({stable_canon, body, slot, stub_addr});
            // Keep Scope::Local so `canon` stays out of MR->getSymbols() / WaitingOnGraph;
            // external callers obtain the same StubAddr on demand via ManifestDefGenerator.
            G->makeAbsolute(*eit->second,
                            llvm::orc::ExecutorAddr::fromPtr(stub_addr));
            ext_by_name.erase(eit);
            continue;
          }
        }

        // NEVER leave a TrampolineTable slot initialized to nullptr! Always arm it with
        // its 16B lazy-compile stub before publishing StubAddr into G so any concurrent
        // call arriving before notifyEmitted(G) finishes patching all slots cleanly
        // enters resolveLazySlot() instead of jumping to ip = 0x0!
        SlotId slot = kInvalidSlotId;
        void* stub_addr = createOrGetLazyFunctionStubLocked(
            canon, module_id, canonical_mod_id, &slot);
        if (!stub_addr) {
          auto slot_res = trampolines_->getOrCreateSlot(canon, nullptr);
          if (!slot_res.ok()) {
            for (const auto& s : newly_claimed) unclaimSymLocked(*s);
            return slot_res.error();
          }
          slot = slot_res.value();
          stub_addr = trampolines_->getStubAddr(slot);
        }
        auto cptr = G->intern(canon);
        claimSymLocked(*cptr);
        newly_claimed.push_back(cptr);
        active_bindings.push_back({stable_canon, body, slot, stub_addr});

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
          G->addAbsoluteSymbol(cptr,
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

      llvm::Error add_res = llvm::Error::success();
      {
        ScopedProfileNs prof_add(profile_enabled_, prof_.obj_add_ns);
        add_res = obj_layer_->add(std::move(rt), std::move(G));
      }
      if (add_res) {
        {
          std::lock_guard<std::mutex> plock(plugin_mu_);
          pending_graph_ctxs_.erase(graph_name);
        }
        for (const auto& s : newly_claimed) unclaimSymLocked(*s);
        return Error::make(ErrorCode::LinkError,
                           "ObjectLinkingLayer::add failed for '" +
                               canonical_mod_id + "': " +
                               llvmErrToString(std::move(add_res)));
      }
      if (!newly_claimed.empty()) probe_sym = newly_claimed.front();
    }

    if (probe_sym && module_id != kInvalidModuleId) {
      std::lock_guard<std::mutex> lock(mod_mu_);
      mod_states_[module_id].probe_sym = std::move(probe_sym);
    }
    return Error::success();
  }

  // Allocates (or reuses) a TrampolineTable slot pointing to its 16B lazy-compile stub
  // WITHOUT compiling or materializing `module_id` yet.
  // Caller MUST hold `sym_claim_mu_`.
  void* createOrGetLazyFunctionStubLocked(
      std::string_view canonical_name,
      ModuleId module_id,
      std::string_view canonical_mod_id = {},
      SlotId* slot_out = nullptr) {
    auto slot_res = trampolines_->getOrCreateSlot(canonical_name, nullptr);
    if (!slot_res.ok()) return nullptr;
    SlotId slot = slot_res.value();
    void* lazy_stub = trampolines_->getOrCreateLazyStub(slot);
    if (!lazy_stub) return nullptr;
    void* stub_addr = trampolines_->getStubAddr(slot);
    if (slot_out) *slot_out = slot;

    llvm::StringRef stable_key = internSymKeyLocked(
        llvm::StringRef(canonical_name.data(), canonical_name.size()));
    (void)canonical_mod_id;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      if (slot >= lazy_slots_.size()) {
        lazy_slots_.resize(static_cast<size_t>(slot) + 1);
      }
      auto& entry = lazy_slots_[slot];
      if (entry.canonical_name.empty()) {
        entry.canonical_name = stable_key;
        entry.module_id = module_id;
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

    ScopedProfileNs prof_lazy(profile_enabled_, prof_.resolve_lazy_ns);
    LazySlotInfo info;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      if (slot_id >= lazy_slots_.size() || lazy_slots_[slot_id].canonical_name.empty()) {
        std::cerr << "[llvmvm:lazy] FATAL: unknown lazy slot " << slot_id << "\n";
        std::abort();
      }
      info = lazy_slots_[slot_id];
    }

    std::string_view canon_sv(info.canonical_name.data(), info.canonical_name.size());
    if (info.module_id != kInvalidModuleId) {
      if (auto err = materializeModule(info.module_id); err) {
        std::cerr << "[llvmvm:lazy] FATAL: failed to materialize module "
                  << info.module_id << " for '" << canon_sv
                  << "': " << err.message << "\n";
        std::abort();
      }
    }

    std::string body_sym;
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      body_sym = getCanonBodyLocked(info.canonical_name);
    }

    SteadyClock::time_point orc_t0{};
    if (profile_enabled_) orc_t0 = SteadyClock::now();
    auto sym_or_err = lookupAll(body_sym);
    if (profile_enabled_) {
      prof_.lookup_orc_ns.fetch_add(elapsedNs(orc_t0), std::memory_order_relaxed);
    }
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
        if (void* ext = shims_->externalLibs().resolveSymbol(canon_sv)) {
          trampolines_->casTarget(slot_id, now, ext);
          void* live = trampolines_->getTarget(slot_id);
          return live ? live : ext;
        }
      }
      std::cerr << "[llvmvm:lazy] FATAL: failed to link lazy function '"
                << canon_sv << "' (body '" << body_sym
                << "', module " << info.module_id << "): " << err_msg << "\n";
      std::abort();
    }

    // `lookupAll(body_sym)` returned SymbolState::Ready for THIS specific body symbol:
    // ONLY upgrade `slot_id` itself.
    void* body_addr = sym_or_err->getAddress().toPtr<void*>();
    void* target = trampolines_->getTarget(slot_id);
    if (target == nullptr || trampolines_->isLazyStub(target)) {
      void* desired = body_addr;
      if (tier0_provider_ &&
          (cfg_.tier_policy != TierPolicy::Tier1Only ||
           !cfg_.interpret_filter_regex.empty())) {
        std::string mod_canon;
        if (manifest_ && info.module_id != kInvalidModuleId) {
          if (auto desc_opt = manifest_->getModule(info.module_id)) {
            mod_canon = desc_opt->canonical_id;
          }
        }
        if (!mod_canon.empty()) {
          if (void* t0 = tier0_provider_(canon_sv, mod_canon)) {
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
      auto abortClaimed = [&]() {
        for (ModuleId c : claimed_bitcode) {
          auto& cst = mod_states_[c];
          cst.state = ModLoadState::NotLoaded;
          cst.last_error = Error::success();
        }
        mod_cv_.notify_all();
      };
      for (ModuleId mid : mods) {
        if (!seen.insert(mid).second) continue;
        if (isModuleExcluded(mid)) {
          abortClaimed();
          return Error::make(ErrorCode::Unsupported, "module excluded by dirty fence");
        }
        auto& st = mod_states_[mid];
        if (st.state == ModLoadState::Loaded) continue;
        if (st.state == ModLoadState::Failed) {
          Error err = st.last_error;
          abortClaimed();
          return err;
        }
        if (st.state == ModLoadState::Loading) {
          if (st.loading_tid != std::this_thread::get_id()) {
            native_or_wait.push_back(mid);
          }
          continue;
        }
        auto desc_opt = manifest_->getModule(mid);
        if (!desc_opt) {
          abortClaimed();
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
          DeferredMetaInfo def_info;
          DeferredMetaInfo* def_ptr = nullptr;
          const hotswap::ModuleMetadataExtract* meta_ptr = &comp.metadata;
          if (comp.metadata_deferred) {
            def_info.source_file = std::move(comp.source_file);
            def_info.cache_key = std::move(comp.cache_key);
            def_info.symbol_count = comp.symbol_count;
            def_ptr = &def_info;
            meta_ptr = nullptr;
          }
          mod_err = addPreparedLinkGraph(
              mid, desc_opt->canonical_id, std::move(comp.object_buffer),
              /*is_native_elf=*/false, comp.rewrite.trampoline_bindings,
              meta_ptr, default_rt, comp.already_normalized, def_ptr);
          if (!mod_err) {
            uint64_t n =
                bitcode_modules_loaded_.fetch_add(1, std::memory_order_relaxed) + 1;
            maybeDumpProfile(n);
          }
        }
        {
          std::lock_guard<std::mutex> lock(mod_mu_);
          auto& st = mod_states_[mid];
          if (mod_err) {
            if (mod_err.code == ErrorCode::Unsupported &&
                has_excluded_dirty_.load(std::memory_order_acquire)) {
              st.state = ModLoadState::NotLoaded;
              st.last_error = Error::success();
            } else {
              st.state = ModLoadState::Failed;
              st.last_error = mod_err;
            }
            if (!first_err) first_err = mod_err;
          } else {
            st.state = ModLoadState::Loaded;
            st.bitcode_ctors = std::move(ctors);
            if (descendant_tracker_) descendant_tracker_->markLoaded(mid);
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
    if (isModuleExcluded(module_id)) {
      return Error::make(ErrorCode::Unsupported, "module excluded by dirty fence");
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
        if (err.code == ErrorCode::Unsupported &&
            has_excluded_dirty_.load(std::memory_order_acquire)) {
          st.state = ModLoadState::NotLoaded;
          st.last_error = Error::success();
        } else {
          st.state = ModLoadState::Failed;
          st.last_error = err;
        }
      } else {
        st.state = ModLoadState::Loaded;
        st.bitcode_ctors = std::move(ctors);
        if (descendant_tracker_) descendant_tracker_->markLoaded(module_id);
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

      // addPreparedLinkGraph normalizes SHT_CREL -> SHT_RELA and section permissions once.
      if (auto err = addPreparedLinkGraph(module_id, desc.canonical_id,
                                          std::move(raw_res.value()),
                                          /*is_native_elf=*/true, {}, nullptr, rt,
                                          /*already_normalized=*/false);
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
    DeferredMetaInfo def_info;
    DeferredMetaInfo* def_ptr = nullptr;
    const hotswap::ModuleMetadataExtract* meta_ptr = &comp.metadata;
    if (comp.metadata_deferred) {
      def_info.source_file = std::move(comp.source_file);
      def_info.cache_key = std::move(comp.cache_key);
      def_info.symbol_count = comp.symbol_count;
      def_ptr = &def_info;
      meta_ptr = nullptr;
    }
    if (auto err = addPreparedLinkGraph(
            module_id, desc.canonical_id, std::move(comp.object_buffer),
            /*is_native_elf=*/false, comp.rewrite.trampoline_bindings,
            meta_ptr, rt, comp.already_normalized, def_ptr);
        err) {
      return finishState(err);
    }

    uint64_t n =
        bitcode_modules_loaded_.fetch_add(1, std::memory_order_relaxed) + 1;
    maybeDumpProfile(n);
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

  Result<PreparedSwapObject> prepareSwapObject(
      const SwapCompileRequest& req,
      const std::unordered_set<std::string>& already_initialized_globals,
      SwapCompileTimings* timings_out) const {
    const std::string mod_id =
        req.input.module_id.empty() ? req.input.bitcode_path : req.input.module_id;

    auto t_read = SteadyClock::now();
    auto file_buf_or_ec = llvm::MemoryBuffer::getFile(req.input.bitcode_path);
    if (!file_buf_or_ec) {
      return Error::make(ErrorCode::IOError,
                         "compileModuleForSwap: failed to read '" +
                             req.input.bitcode_path +
                             "': " + file_buf_or_ec.getError().message());
    }
    if (timings_out) timings_out->read_ms = elapsedMs(t_read);

    auto t_load = SteadyClock::now();
    llvm::LLVMContext ctx;
    auto loaded_res = ir::BitcodeLoader::loadSubModuleFromMemory(
        (*file_buf_or_ec)->getMemBufferRef(), req.input.sub_module_index, ctx,
        mod_id);
    if (!loaded_res.ok()) return loaded_res.error();
    if (timings_out) timings_out->load_ms = elapsedMs(t_load);

    llvm::Module& M = *loaded_res.value().module;

    auto t_meta = SteadyClock::now();
    hotswap::ModuleMetadataExtract meta = ir::extractModuleMetadata(
        M, mod_id, loaded_res.value().bitcode_sha256);
    meta.provenance.generation = req.new_generation;
    if (timings_out) timings_out->meta_ms = elapsedMs(t_meta);

    auto t_passes = SteadyClock::now();
    if (auto err = ir::runLowerLTOIntrinsicsPass(M); err) return err;
    if (auto err = ir::runTLSModelPass(M, native_elf_tls_symbols_); err) {
      return err;
    }

    ir::HotswapPassOptions hopts;
    hopts.module_id = mod_id;
    hopts.generation = req.new_generation;
    hopts.preserved_globals = req.preserved_globals;
    hopts.suppress_existing_ctors = true;
    hopts.already_initialized_globals = already_initialized_globals;
    hopts.rewrite_calls_through_trampolines = true;

    auto rewrite_res = ir::runHotswapRewritePass(M, hopts);
    if (!rewrite_res.ok()) return rewrite_res.error();
    if (timings_out) timings_out->passes_ms = elapsedMs(t_passes);

    meta.trampoline_bindings = rewrite_res.value().trampoline_bindings;
    meta.ctors = rewrite_res.value().ctors;

    const uint8_t swap_opt = resolveSwapOptLevel(req.codegen_opt_level);
    auto t_cg = SteadyClock::now();
    auto obj_res = emitObjectFromModule(M, target_triple_, target_cpu_, swap_opt,
                                        /*use_emulated_tls=*/true);
    if (!obj_res.ok()) return obj_res.error();
    if (timings_out) timings_out->codegen_ms = elapsedMs(t_cg);

    auto t_norm = SteadyClock::now();
    auto norm_res =
        ir::BitcodeLoader::normalizeElfBuffer(std::move(obj_res.value()));
    if (!norm_res.ok()) return norm_res.error();
    if (timings_out) timings_out->normalize_ms = elapsedMs(t_norm);

    PreparedSwapObject prep;
    prep.mod_id = mod_id;
    prep.new_generation = req.new_generation;
    prep.metadata = std::move(meta);
    prep.rewrite = std::move(rewrite_res.value());
    prep.object_buffer = std::move(norm_res.value());
    return prep;
  }

  void reclaimResourceInternal(hotswap::GenerationResourceHandle handle) {
    if (handle == hotswap::kInvalidResourceHandle) return;
    symbols_->removeResource(handle);  // Before its address range can be reused.
    llvm::orc::ResourceTrackerSP rt;
    {
      std::lock_guard<std::mutex> lock(rt_mu_);
      auto it = resource_trackers_.find(handle);
      if (it == resource_trackers_.end()) return;
      rt = std::move(it->second);
      resource_trackers_.erase(it);
    }
    if (rt) {
      if (auto err = rt->remove()) {
        llvm::consumeError(std::move(err));
      }
    }
  }

  Result<LinkedSwapHandle> addPreparedSwapGraph(
      PreparedSwapObject prep,
      const std::unordered_map<std::string, void*>& preserved_globals,
      SwapCompileTimings* timings_out) {
    auto t_jl = SteadyClock::now();
    const std::string graph_name =
        prep.mod_id + "#gen" + std::to_string(prep.new_generation) + "#" +
        std::to_string(graph_seq_.fetch_add(1, std::memory_order_relaxed));
    auto buf_ref =
        llvm::MemoryBufferRef(prep.object_buffer->getBuffer(), graph_name);
    auto graph_or_err = llvm::jitlink::createLinkGraphFromObject(
        buf_ref, es_->getSymbolStringPool());
    if (!graph_or_err) {
      return Error::make(ErrorCode::LinkError,
                         "compileModuleForSwap: createLinkGraphFromObject failed: " +
                             llvmErrToString(graph_or_err.takeError()));
    }
    std::unique_ptr<llvm::jitlink::LinkGraph> G = std::move(*graph_or_err);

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

    auto rt = guest_jd_->createResourceTracker();
    hotswap::GenerationResourceHandle handle =
        next_rt_handle_.fetch_add(1, std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> lock(rt_mu_);
      resource_trackers_[handle] = rt;
    }

    auto graph_ctx = std::make_shared<GraphLinkContext>();
    graph_ctx->backing_buffer = std::move(prep.object_buffer);
    graph_ctx->graph_name = graph_name;
    graph_ctx->module_id = prep.mod_id;
    graph_ctx->generation = prep.new_generation;
    graph_ctx->is_native_elf = false;
    graph_ctx->capture_for_swap = true;
    graph_ctx->symbol_resource = handle;

    llvm::orc::SymbolLookupSet probe_set;
    std::unordered_map<std::string, std::string> body_remap;
    std::vector<std::string> newly_claimed;
    Error add_err = Error::success();
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      std::vector<std::pair<std::string, std::string>> new_fn_canons;
      std::unordered_set<std::string> body_names;

      for (const auto& [canon, body] : prep.rewrite.trampoline_bindings) {
        body_names.insert(body);

        auto existing_slot = trampolines_->lookupSlot(canon);
        SlotId slot = kInvalidSlotId;
        bool is_new_fn = false;
        if (existing_slot) {
          slot = *existing_slot;
        } else {
          auto slot_res = trampolines_->getOrCreateSlot(canon, nullptr);
          if (!slot_res.ok()) {
            for (const auto& s : newly_claimed) unclaimSymLocked(s);
            add_err = slot_res.error();
            break;
          }
          slot = slot_res.value();
          if (trampolines_->getOrCreateLazyStub(slot)) {
            llvm::StringRef stable_canon = setCanonTargetLocked(
                canon, body, kInvalidModuleId, /*overwrite=*/false);
            {
              std::lock_guard<std::mutex> llock(lazy_mu_);
              if (slot >= lazy_slots_.size()) {
                lazy_slots_.resize(static_cast<size_t>(slot) + 1);
              }
              auto& entry = lazy_slots_[slot];
              if (entry.canonical_name.empty()) {
                entry.canonical_name = stable_canon;
                entry.module_id = kInvalidModuleId;
              }
            }
            new_fn_canons.emplace_back(canon, body);
          }
          is_new_fn = true;
        }
        void* stub_addr = trampolines_->getStubAddr(slot);

        auto eit = ext_by_name.find(canon);
        if (eit != ext_by_name.end()) {
          llvm::jitlink::Symbol* sym = eit->second;
          G->makeAbsolute(*sym, llvm::orc::ExecutorAddr::fromPtr(stub_addr));
          if (is_new_fn && claimSymLocked(canon)) {
            newly_claimed.push_back(canon);
            sym->setScope(llvm::jitlink::Scope::Default);
            sym->setLinkage(llvm::jitlink::Linkage::Strong);
            sym->setLive(true);
          }
          ext_by_name.erase(eit);
        } else if (is_new_fn && claimSymLocked(canon)) {
          newly_claimed.push_back(canon);
          G->addAbsoluteSymbol(G->intern(canon),
                               llvm::orc::ExecutorAddr::fromPtr(stub_addr), 0,
                               llvm::jitlink::Linkage::Strong,
                               llvm::jitlink::Scope::Default, /*IsLive=*/true);
        }
      }

      if (!add_err) {
        std::vector<llvm::jitlink::Symbol*> defined_snapshot(
            G->defined_symbols().begin(), G->defined_symbols().end());
        for (auto* Sym : defined_snapshot) {
          if (!Sym->hasName() || (*Sym->getName()).empty() ||
              Sym->getScope() == llvm::jitlink::Scope::Local) {
            continue;
          }
          std::string sname((*Sym->getName()).data(), (*Sym->getName()).size());
          if (body_names.count(sname)) {
            std::string final_name = sname;
            // Disambiguate duplicate `linkonce_odr` versioned body symbols across
            // distinct modules that are swapped at the same per-module generation.
            if (isSymClaimedLocked(final_name)) {
              final_name =
                  sname + "$g" +
                  std::to_string(graph_seq_.fetch_add(1, std::memory_order_relaxed));
              Sym->setName(G->intern(final_name));
              body_remap[sname] = final_name;
            }
            Sym->setLive(true);
            if (Sym->getScope() == llvm::jitlink::Scope::Hidden) {
              Sym->setScope(llvm::jitlink::Scope::Default);
            }
            probe_set.add(es_->intern(final_name));
            if (claimSymLocked(final_name)) {
              newly_claimed.push_back(final_name);
            }
          } else if (sname.starts_with("DW.ref.")) {
            Sym->setScope(llvm::jitlink::Scope::Local);
          } else if (isSymClaimedLocked(sname)) {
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
            Sym->setLive(true);
            claimSymLocked(sname);
            newly_claimed.push_back(sname);
            probe_set.add(es_->intern(sname));
          }
        }

        if (!body_remap.empty()) {
          for (const auto& [canon, body] : new_fn_canons) {
            auto rit = body_remap.find(body);
            if (rit != body_remap.end()) {
              (void)setCanonTargetLocked(canon, rit->second, kInvalidModuleId,
                                         /*overwrite=*/true);
            }
          }
        }

        {
          std::lock_guard<std::mutex> plock(plugin_mu_);
          pending_graph_ctxs_[graph_name] = graph_ctx;
        }

        if (auto err = obj_layer_->add(rt, std::move(G))) {
          {
            std::lock_guard<std::mutex> plock(plugin_mu_);
            pending_graph_ctxs_.erase(graph_name);
          }
          for (const auto& s : newly_claimed) unclaimSymLocked(s);
          add_err = Error::make(
              ErrorCode::LinkError,
              "compileModuleForSwap: ObjectLinkingLayer::add failed: " +
                  llvmErrToString(std::move(err)));
        }
      }
    }
    if (timings_out) timings_out->jitlink_ms = elapsedMs(t_jl);
    if (add_err) {
      reclaimResourceInternal(handle);
      return add_err;
    }

    LinkedSwapHandle out;
    out.mod_id = std::move(prep.mod_id);
    out.new_generation = prep.new_generation;
    out.metadata = std::move(prep.metadata);
    out.rewrite = std::move(prep.rewrite);
    out.graph_ctx = std::move(graph_ctx);
    out.body_remap = std::move(body_remap);
    out.probe_set = std::move(probe_set);
    out.newly_claimed = std::move(newly_claimed);
    out.handle = handle;
    return out;
  }

  void abandonLinkedSwap(LinkedSwapHandle& linked) {
    if (linked.handle != hotswap::kInvalidResourceHandle) {
      reclaimResourceInternal(linked.handle);
      linked.handle = hotswap::kInvalidResourceHandle;
    }
    if (!linked.newly_claimed.empty()) {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      for (const auto& s : linked.newly_claimed) unclaimSymLocked(s);
      linked.newly_claimed.clear();
    }
  }

  Result<hotswap::CompiledSwapArtifact> finalizeLinkedSwap(
      LinkedSwapHandle linked,
      SwapCompileTimings* timings_out,
      SteadyClock::time_point t_total_start) {
    // Wait for EVERY winning symbol in this swap generation (and its own transitive
    // dependencies under LLVM 23's per-block SymbolDependenceGroups) to reach
    // SymbolState::Ready BEFORE returning to HotswapManager!
    auto t_lk = SteadyClock::now();
    if (!linked.probe_set.empty()) {
      std::optional<llvm::Error> probe_err;
      {
        std::lock_guard<std::recursive_mutex> orc_lock(orc_lookup_mu_);
        auto probe_res = es_->lookup(
            llvm::orc::JITDylibSearchOrder{
                {guest_jd_, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
            std::move(linked.probe_set));
        if (!probe_res) {
          probe_err.emplace(probe_res.takeError());
        }
      }
      if (probe_err) {
        abandonLinkedSwap(linked);
        return Error::make(ErrorCode::LinkError,
                           "compileModuleForSwap: linking swap generation failed: " +
                               llvmErrToString(std::move(*probe_err)));
      }
    }
    if (timings_out) timings_out->lookup_ms = elapsedMs(t_lk);

    hotswap::CompiledSwapArtifact artifact;
    artifact.module_id = std::move(linked.mod_id);
    artifact.generation = linked.new_generation;
    artifact.metadata = std::move(linked.metadata);
    artifact.code_ranges = linked.graph_ctx->captured_code_ranges;
    artifact.approx_bytes = linked.graph_ctx->captured_bytes;
    artifact.resource_handle = linked.handle;

    // Populate live addresses for newly linked non-function symbols (e.g. newly introduced
    // `_ZTV*`/`_ZTI*`/`_ZTS*` vtables/RTTI or new mutable globals) so MetadataStore tracks
    // them and gen 3+ swaps preserve their addresses in place!
    for (auto& sym : artifact.metadata.symbols) {
      if (sym.kind == SymbolKind::Function) continue;
      auto it = linked.graph_ctx->captured_symbols.find(sym.mangled_name);
      if (it != linked.graph_ctx->captured_symbols.end() && it->second) {
        sym.canonical_addr = it->second;
        sym.current_impl_addr = it->second;
        sym.current_tier = Tier::Tier1Jit;
      }
    }

    auto resolveBodyName = [&](const std::string& body) -> const std::string& {
      auto rit = linked.body_remap.find(body);
      return (rit != linked.body_remap.end()) ? rit->second : body;
    };

    for (const auto& [canon, body] : linked.rewrite.trampoline_bindings) {
      auto it = linked.graph_ctx->captured_symbols.find(resolveBodyName(body));
      if (it != linked.graph_ctx->captured_symbols.end() && it->second) {
        artifact.compiled_functions.emplace_back(canon, it->second, Tier::Tier1Jit);
      }
    }

    for (const auto& [prio, ctor_canon] : linked.rewrite.ctors) {
      (void)prio;
      std::string ctor_body =
          makeVersionedBodyName(ctor_canon, linked.new_generation);
      auto it = linked.graph_ctx->captured_symbols.find(resolveBodyName(ctor_body));
      if (it != linked.graph_ctx->captured_symbols.end() && it->second) {
        artifact.new_ctors.push_back(reinterpret_cast<void (*)()>(it->second));
      }
    }

    if (timings_out) {
      timings_out->total_ms = elapsedMs(t_total_start);
      artifact.timings.load_ms = timings_out->read_ms + timings_out->load_ms;
      artifact.timings.meta_ms = timings_out->meta_ms;
      artifact.timings.passes_ms = timings_out->passes_ms;
      artifact.timings.codegen_ms =
          timings_out->codegen_ms + timings_out->normalize_ms;
      artifact.timings.jitlink_ms = timings_out->jitlink_ms;
      artifact.timings.lookup_ms = timings_out->lookup_ms;
      artifact.timings.compile_ms = timings_out->total_ms;
      artifact.timings.total_ms = timings_out->total_ms;
      if (profile_enabled_ || cfg_.verbose) {
        std::fprintf(
            stderr,
            "[llvmvm:swap] %s gen=%u total=%.1fms (read=%.1f load=%.1f meta=%.1f "
            "pass=%.1f cg=%.1f norm=%.1f jl=%.1f lk=%.1f)\n",
            artifact.module_id.c_str(), artifact.generation, timings_out->total_ms,
            timings_out->read_ms, timings_out->load_ms, timings_out->meta_ms,
            timings_out->passes_ms, timings_out->codegen_ms,
            timings_out->normalize_ms, timings_out->jitlink_ms,
            timings_out->lookup_ms);
      }
    }

    return artifact;
  }

  // ==========================================================================
  // Warmset preload
  // ==========================================================================

  struct PreloadedFileEntry {
    PreloadedFileStamp active;      // Effective path (overlay or base) + (mtime, size) loaded
    std::string base_path;          // Canonical absolute base path under manifest baseDir()
    std::string overlay_path;       // Canonical absolute overlay path (empty if overlay unset)
    std::string canonical_base_id;  // Canonical module ID stripped of `#<sub_idx>`
  };

  PreloadedFileEntry makePreloadedEntry(const index::ModuleDescriptor& desc) const {
    PreloadedFileEntry entry;
    entry.base_path = baseModuleSourceFile(desc);
    entry.overlay_path = overlayPathForBase(entry.base_path);
    entry.canonical_base_id = std::string(stripSubModuleSuffix(desc.canonical_id));
    if (!entry.overlay_path.empty()) {
      auto ov_stamp = PreloadedFileStamp::read(entry.overlay_path);
      if (ov_stamp.size >= 0) {
        entry.active = std::move(ov_stamp);
        return entry;
      }
    }
    entry.active = PreloadedFileStamp::read(entry.base_path);
    return entry;
  }

  uint32_t preloadThreadCount(size_t work_items) const {
    uint32_t n = cfg_.compile_threads;
    if (n == 0) {
      unsigned hw = std::thread::hardware_concurrency();
      n = std::min<uint32_t>(32, hw ? hw : 4);
    }
    return static_cast<uint32_t>(
        std::clamp<size_t>(work_items, 1, std::max<uint32_t>(1, n)));
  }

  // Runs fn(i) for i in [0, n) on up to `num_threads` threads and joins them all.
  template <typename Fn>
  static void parallelFor(size_t n, uint32_t num_threads, Fn&& fn) {
    if (num_threads <= 1 || n <= 1) {
      for (size_t i = 0; i < n; ++i) fn(i);
      return;
    }
    std::atomic<size_t> next{0};
    auto worker = [&]() {
      for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < n;) fn(i);
    };
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (uint32_t t = 0; t < num_threads; ++t) threads.emplace_back(worker);
    for (auto& th : threads) th.join();
  }

  static size_t countProcessThreads() {
    std::error_code ec;
    size_t n = 0;
    for (std::filesystem::directory_iterator it("/proc/self/task", ec), end;
         !ec && it != end; it.increment(ec)) {
      ++n;
    }
    return n;
  }

  // Looks up `syms` to SymbolState::Ready, emitting LinkGraphs as needed. ORC fails a whole
  // lookup if any one symbol fails, so a failing batch is bisected to isolate it. Returns the
  // number of symbols that could not be resolved.
  size_t lookupBisecting(llvm::ArrayRef<llvm::orc::SymbolStringPtr> syms,
                         llvm::orc::SymbolLookupFlags flags,
                         llvm::orc::SymbolMap* out = nullptr) {
    if (syms.empty()) return 0;
    llvm::orc::SymbolLookupSet set;
    for (const auto& s : syms) set.add(s, flags);
    std::unique_lock<std::recursive_mutex> orc_lock(orc_lookup_mu_);
    auto res = es_->lookup(
        llvm::orc::JITDylibSearchOrder{
            {guest_jd_, llvm::orc::JITDylibLookupFlags::MatchAllSymbols}},
        std::move(set));
    orc_lock.unlock();
    if (res) {
      const size_t missing = syms.size() - res->size();
      if (out) {
        for (auto& [name, def] : *res) (*out)[name] = def;
      }
      return missing;
    }
    if (syms.size() == 1) {
      std::string msg = llvmErrToString(res.takeError());
      if (cfg_.verbose) {
        const size_t idx = preload_skip_logged_.fetch_add(1, std::memory_order_relaxed);
        if (!in_preload_.load(std::memory_order_relaxed) || idx < kMaxPreloadSkipLogs) {
          std::fprintf(stderr, "[llvmvm:warmset] skipping '%s': %s\n",
                       (*syms[0]).str().c_str(), msg.c_str());
        }
      }
      return 1;
    }
    llvm::consumeError(res.takeError());
    const size_t half = syms.size() / 2;
    return lookupBisecting(syms.take_front(half), flags, out) +
           lookupBisecting(syms.drop_front(half), flags, out);
  }

  size_t lookupReadyInBatches(const std::vector<llvm::orc::SymbolStringPtr>& syms,
                              llvm::orc::SymbolLookupFlags flags,
                              size_t batch_size,
                              llvm::orc::SymbolMap* out = nullptr) {
    size_t failed = 0;
    llvm::ArrayRef<llvm::orc::SymbolStringPtr> rest(syms);
    while (!rest.empty()) {
      const size_t n = std::min(batch_size, rest.size());
      failed += lookupBisecting(rest.take_front(n), flags, out);
      rest = rest.drop_front(n);
    }
    return failed;
  }

  // Points every lazy-stubbed slot of a loaded module at its linked body, exactly as
  // resolveLazySlot() would on first call. Slots below `implied_end` are marked as needing no
  // warmset entry: linking the same modules creates and upgrades them again.
  size_t upgradeLinkedLazySlots(SlotId implied_end, size_t* errors) {
    if (cfg_.tier_policy != TierPolicy::Tier1Only ||
        !cfg_.interpret_filter_regex.empty()) {
      return 0;  // Tier 0 closures are chosen per slot on first call.
    }
    std::vector<LazySlotInfo> slots;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      slots = lazy_slots_;
    }
    std::unordered_set<ModuleId> loaded;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, st] : mod_states_) {
        if (st.state == ModLoadState::Loaded) loaded.insert(mid);
      }
    }

    std::vector<std::pair<SlotId, llvm::orc::SymbolStringPtr>> pending;
    std::vector<llvm::orc::SymbolStringPtr> bodies;
    llvm::DenseSet<llvm::orc::SymbolStringPtr> seen;
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      for (size_t i = 0; i < slots.size(); ++i) {
        const auto& info = slots[i];
        const SlotId slot = static_cast<SlotId>(i);
        if (info.canonical_name.empty() || !loaded.count(info.module_id) ||
            !trampolines_->isLazyStub(trampolines_->getTarget(slot))) {
          continue;
        }
        std::string body = getCanonBodyLocked(info.canonical_name);
        if (!isSymClaimedLocked(body)) continue;  // Not defined by any loaded graph.
        auto sym = es_->intern(body);
        if (seen.insert(sym).second) bodies.push_back(sym);
        pending.emplace_back(slot, std::move(sym));
      }
    }

    llvm::orc::SymbolMap ready;
    *errors += lookupReadyInBatches(
        bodies, llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol,
        /*batch_size=*/4096, &ready);

    size_t upgraded = 0;
    std::lock_guard<std::mutex> lazy_lock(lazy_mu_);
    for (const auto& [slot, sym] : pending) {
      auto it = ready.find(sym);
      if (it == ready.end()) continue;
      void* stub = trampolines_->getTarget(slot);
      if (trampolines_->isLazyStub(stub) &&
          trampolines_->casTarget(slot, stub,
                                  it->second.getAddress().toPtr<void*>())) {
        ++upgraded;
        if (slot < implied_end) lazy_slots_[slot].implied_by_module = true;
      }
    }
    return upgraded;
  }

  enum class PreloadModOutcome { Loaded, Excluded, Failed };

  PreloadModOutcome preloadModule(ModuleId mid) {
    auto err = materializeModule(mid);
    if (!err) return PreloadModOutcome::Loaded;
    const bool excluded = (err.code == ErrorCode::Unsupported &&
                           has_excluded_dirty_.load(std::memory_order_acquire));
    if (cfg_.verbose && !excluded) {
      const size_t idx = preload_skip_logged_.fetch_add(1, std::memory_order_relaxed);
      if (!in_preload_.load(std::memory_order_relaxed) || idx < kMaxPreloadSkipLogs) {
        std::fprintf(stderr, "[llvmvm:warmset] skipping module %u: %s\n", mid,
                     err.message.c_str());
      }
    }
    if (err.code != ErrorCode::LinkError) {
      // Possibly transient (e.g. mid-rebuild) or deferred by --exclude-dirty: let post-build
      // top-up or forked children load it cleanly on demand.
      std::lock_guard<std::mutex> lock(mod_mu_);
      auto& ms = mod_states_[mid];
      ms.state = ModLoadState::NotLoaded;
      ms.last_error = Error::success();
    }
    return excluded ? PreloadModOutcome::Excluded : PreloadModOutcome::Failed;
  }

  // True if `desc` needs no codegen: a native object, or bitcode already in the ObjectCache.
  bool isCompiled(const index::ModuleDescriptor& desc) const {
    if (desc.kind == index::ManifestModuleKind::NativeElf) return true;
    if (!cache_ || !hasUsableManifestSha(desc)) return false;
    for (CodegenTier tier : lookup_tiers_) {
      if (cache_->contains(cacheKey(desc.content_sha256_hex, desc.sub_module_index, tier))) {
        return true;
      }
    }
    return false;
  }

  // Adds `desc` to the ObjectCache at `tier`. Returns false if it was there already.
  Result<bool> prewarmModule(const index::ModuleDescriptor& desc, CodegenTier tier) {
    if (isPrewarmed(desc, tier)) return false;
    auto raw_res = readModuleRawBytes(desc);
    if (!raw_res.ok()) return raw_res.error();
    // Hash what was actually read, in case the file is being rebuilt.
    const std::string sha = hashBuffer(*raw_res.value());
    const std::string key = cacheKey(sha, desc.sub_module_index, tier);
    if (cache_->contains(key)) return false;
    auto obj = compileBitcode(desc, *raw_res.value(), sha, tier);
    if (!obj.ok()) return obj.error();
    if (!cache_->contains(key)) {
      return Error::make(ErrorCode::IOError, "cannot write to the object cache");
    }
    return true;
  }

  bool isPrewarmed(const index::ModuleDescriptor& desc, CodegenTier tier) const {
    return hasUsableManifestSha(desc) &&
           cache_->contains(cacheKey(desc.content_sha256_hex, desc.sub_module_index, tier));
  }

  PrewarmCacheStats prewarmCache(const WarmsetData* ws, const PrewarmCacheOptions& opts) {
    const auto t0 = SteadyClock::now();
    const CodegenTier tier = opts.opt_level == 2 ? kPostLinkTier : CodegenTier{opts.opt_level};
    PrewarmCacheStats st;
    std::unordered_set<std::string_view> wanted;
    if (ws) wanted.insert(ws->module_canonical_ids.begin(), ws->module_canonical_ids.end());

    std::vector<index::ModuleDescriptor> mods;
    for (ModuleId mid = 0; mid < manifest_->moduleCount(); ++mid) {
      auto desc = manifest_->getModule(mid);
      if (!desc || (ws && !wanted.erase(desc->canonical_id))) continue;
      if (desc->kind != index::ManifestModuleKind::NativeElf) mods.push_back(std::move(*desc));
    }
    st.unknown = wanted.size();
    st.selected = mods.size();

    const size_t threads = std::min<size_t>(
        mods.size(), opts.threads ? opts.threads : std::thread::hardware_concurrency());
    std::vector<uint8_t> is_cached(mods.size());
    parallelFor(mods.size(), threads, [&](size_t i) { is_cached[i] = isPrewarmed(mods[i], tier); });
    std::vector<const index::ModuleDescriptor*> todo;
    for (size_t i = 0; i < mods.size(); ++i) {
      if (is_cached[i]) {
        ++st.cached;
      } else {
        todo.push_back(&mods[i]);
      }
    }
    if (opts.limit && todo.size() > opts.limit) {
      st.remaining = todo.size() - opts.limit;
      todo.resize(opts.limit);
    }

    std::atomic<size_t> done{0}, compiled{0}, cached{0}, failed{0};
    parallelFor(todo.size(), threads, [&](size_t i) {
      auto res = prewarmModule(*todo[i], tier);
      if (!res.ok()) {
        failed.fetch_add(1, std::memory_order_relaxed);
        std::fprintf(stderr, "[llvmvm:prewarm] %s: %s\n", todo[i]->canonical_id.c_str(),
                     res.error().message.c_str());
      } else {
        (res.value() ? compiled : cached).fetch_add(1, std::memory_order_relaxed);
      }
      const size_t n = done.fetch_add(1, std::memory_order_relaxed) + 1;
      if (n % 500 == 0) {
        std::fprintf(stderr, "[llvmvm:prewarm] %zu/%zu modules, %.1fs\n", n, todo.size(),
                     elapsedMs(t0) / 1000);
      }
    });
    st.compiled = compiled.load();
    st.cached += cached.load();
    st.failed = failed.load();
    st.elapsed_ms = elapsedMs(t0);
    return st;
  }

  WarmsetPreloadStats preloadWarmset(const WarmsetData& ws) {
    const auto t0 = SteadyClock::now();
    WarmsetPreloadStats st;
    st.requested_modules = ws.module_canonical_ids.size();
    if (!manifest_ || !manifest_->isOpen()) {
      st.skipped_errors = st.requested_modules;
      return st;
    }
    preload_skip_logged_.store(0, std::memory_order_relaxed);
    preload_orc_err_logged_.store(0, std::memory_order_relaxed);
    in_preload_.store(true, std::memory_order_release);
    struct PreloadLogGuard {
      Impl* self;
      ~PreloadLogGuard() {
        self->in_preload_.store(false, std::memory_order_release);
        if (!self->cfg_.verbose) return;
        const size_t skips = self->preload_skip_logged_.load(std::memory_order_relaxed);
        if (skips > kMaxPreloadSkipLogs) {
          std::fprintf(stderr,
                       "[llvmvm:warmset] suppressed %zu additional skipping log line(s) "
                       "(total=%zu, sample_cap=%zu)\n",
                       skips - kMaxPreloadSkipLogs, skips, kMaxPreloadSkipLogs);
        }
        const size_t oerrs = self->preload_orc_err_logged_.load(std::memory_order_relaxed);
        if (oerrs > kMaxPreloadOrcErrorLogs) {
          std::fprintf(stderr,
                       "[llvmvm:jit] suppressed %zu additional ORC error log line(s) "
                       "during preload (total=%zu, sample_cap=%zu)\n",
                       oerrs - kMaxPreloadOrcErrorLogs, oerrs, kMaxPreloadOrcErrorLogs);
        }
      }
    } log_guard{this};
    const size_t threads_before = countProcessThreads();
    struct timespec start_ts{};
    ::clock_gettime(CLOCK_REALTIME_COARSE, &start_ts);

    // Snapshot already-loaded modules & stamped base paths so repeated incremental calls
    // (FR-007a `preload_warmset` RPC) are 100% idempotent and O(delta).
    std::unordered_set<ModuleId> already_loaded;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state == ModLoadState::Loaded) already_loaded.insert(mid);
      }
    }
    std::unordered_set<std::string> already_stamped_bases;
    {
      std::lock_guard<std::mutex> lock(preload_mu_);
      already_stamped_bases.reserve(preloaded_files_.size());
      for (const auto& entry : preloaded_files_) {
        already_stamped_bases.insert(entry.base_path);
      }
    }

    // 1. Match canonical IDs and stamp their files BEFORE reading them, so a concurrent
    //    rebuild can only make us report stale, never miss a change.
    std::vector<ModuleId> mods;
    llvm::StringMap<PreloadedFileEntry> stamps;
    size_t matched_total = 0;
    {
      std::unordered_set<std::string_view> wanted(ws.module_canonical_ids.begin(),
                                                  ws.module_canonical_ids.end());
      st.requested_modules = wanted.size();
      const uint32_t mc = manifest_->moduleCount();
      for (ModuleId mid = 0; mid < mc && !wanted.empty(); ++mid) {
        auto desc = manifest_->getModule(mid);
        if (!desc || !wanted.erase(desc->canonical_id)) continue;
        ++matched_total;
        if (already_loaded.count(mid)) continue;  // Already materialized in a prior preload.
        if (isModuleExcluded(mid)) {
          ++st.excluded_modules;
          continue;
        }
        mods.push_back(mid);
        std::string base_path = baseModuleSourceFile(*desc);
        if (already_stamped_bases.count(base_path)) continue;
        auto [it, inserted] = stamps.try_emplace(base_path);
        if (inserted) it->second = makePreloadedEntry(*desc);
      }
    }
    st.matched_modules = matched_total;
    st.skipped_errors += st.requested_modules - matched_total;

    // 2. Compile cache misses into the ObjectCache on all cores. Step 3 uses few threads.
    if (cache_ && cache_->isEnabled() && !mods.empty()) {
      parallelFor(mods.size(), preloadThreadCount(mods.size()), [&](size_t i) {
        auto desc = manifest_->getModule(mods[i]);
        if (desc && !isCompiled(*desc)) (void)compileOrLoadCachedBitcode(*desc);
      });
    }
    const double compile_ms = elapsedMs(t0);

    // 3. Load and link in small blocks. Each worker links the graphs it just parsed, so few
    //    LinkGraphs (many times larger than the code they produce) are alive at once.
    //    Linking is serialized, so more workers only add contention and malloc arenas.
    constexpr size_t kBlock = 64;
    constexpr uint32_t kMaxLinkWorkers = 4;
    std::atomic<size_t> materialized{0};
    std::atomic<size_t> excluded_runtime{0};
    if (!mods.empty()) {
      parallelFor(
          (mods.size() + kBlock - 1) / kBlock,
          std::min(kMaxLinkWorkers, preloadThreadCount(mods.size())), [&](size_t b) {
            const size_t end = std::min(mods.size(), (b + 1) * kBlock);
            std::vector<llvm::orc::SymbolStringPtr> probes;
            for (size_t i = b * kBlock; i < end; ++i) {
              PreloadModOutcome outcome = preloadModule(mods[i]);
              if (outcome == PreloadModOutcome::Excluded) {
                excluded_runtime.fetch_add(1, std::memory_order_relaxed);
                continue;
              }
              if (outcome != PreloadModOutcome::Loaded) continue;
              materialized.fetch_add(1, std::memory_order_relaxed);
              std::lock_guard<std::mutex> lock(mod_mu_);
              if (const auto& p = mod_states_[mods[i]].probe_sym) probes.push_back(p);
            }
            lookupBisecting(probes, llvm::orc::SymbolLookupFlags::RequiredSymbol);
          });
    }
    st.materialized_modules = materialized.load(std::memory_order_relaxed);
    const size_t runtime_excl = excluded_runtime.load(std::memory_order_relaxed);
    st.excluded_modules += runtime_excl;
    st.skipped_errors += mods.size() - st.materialized_modules - runtime_excl;
    drainPendingCustomSectionTriggers();
    const double link_ms = elapsedMs(t0) - compile_ms;

    // 4. Count what linked in this call, including modules pulled in as dependencies.
    std::vector<llvm::orc::SymbolStringPtr> probes;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state == ModLoadState::Loaded && !already_loaded.count(mid) && ms.probe_sym) {
          probes.push_back(ms.probe_sym);
        }
      }
    }
    if (!probes.empty()) {
      const size_t link_failures = lookupReadyInBatches(
          probes, llvm::orc::SymbolLookupFlags::RequiredSymbol, /*batch_size=*/256);
      st.linked_modules = probes.size() - link_failures;
      st.skipped_errors += link_failures;
      drainPendingCustomSectionTriggers();
    }

    // 5. Create canonical stubs for recorded functions, then bypass all linked lazy stubs.
    const SlotId implied_end = trampolines_->slotCount();
    if (!ws.resolved_symbols.empty()) {
      const bool fence_on = has_excluded_dirty_.load(std::memory_order_acquire);
      std::vector<llvm::orc::SymbolStringPtr> canon;
      llvm::DenseSet<llvm::orc::SymbolStringPtr> seen;
      canon.reserve(ws.resolved_symbols.size());
      for (const auto& name : ws.resolved_symbols) {
        if (name.empty()) continue;
        if (fence_on) {
          if (name.starts_with("__emutls_v.") || name.starts_with("__emutls_t.") ||
              name.starts_with("__start_") || name.starts_with("__stop_")) {
            continue;
          }
          std::string_view q = name;
          const bool is_ver = (q.find("$llvmvm_v") != std::string_view::npos);
          if (is_ver) q = q.substr(0, q.find("$llvmvm_v"));
          if (auto sres = manifest_->lookupSymbol(q)) {
            if (isModuleExcluded(sres->module_id)) continue;
            const bool is_lazy_eligible_fn =
                !is_ver &&
                cfg_.tier_policy == TierPolicy::Tier1Only &&
                cfg_.interpret_filter_regex.empty() &&
                (sres->kind == SymbolKind::Function ||
                 (sres->kind == SymbolKind::Alias &&
                  (sres->flags & index::kSymFlagFunction) != 0)) &&
                !isModuleNativeElf(sres->module_id);
            if (!is_lazy_eligible_fn && !isModuleAlreadyLoaded(sres->module_id) &&
                !isModuleCleanVerified(sres->module_id)) {
              // Skip unloaded non-function symbols whose module may be transitively dirty.
              continue;
            }
          }
        }
        auto sym = es_->intern(name);
        if (seen.insert(sym).second) canon.push_back(std::move(sym));
      }
      {
        ScopedOmitExcludedWeak allow_omit(fence_on);
        st.skipped_errors += lookupReadyInBatches(
            canon, llvm::orc::SymbolLookupFlags::WeaklyReferencedSymbol,
            /*batch_size=*/4096);
      }
      drainPendingCustomSectionTriggers();
    }
    st.upgraded_slots = upgradeLinkedLazySlots(implied_end, &st.skipped_errors);

    // 6. Linking may have pulled in newly loaded modules outside the warmset. Their files
    //    were stamped only now, so treat any modified since we started as already stale.
    //    Also filter out any pre-stamped entries whose modules were deferred/unloaded.
    bool stale = false;
    std::unordered_set<std::string> newly_loaded_bases;
    {
      std::vector<ModuleId> newly_loaded;
      {
        std::lock_guard<std::mutex> lock(mod_mu_);
        for (const auto& [mid, ms] : mod_states_) {
          if (ms.state == ModLoadState::Loaded && !already_loaded.count(mid)) {
            newly_loaded.push_back(mid);
          }
        }
      }
      for (ModuleId mid : newly_loaded) {
        auto desc = manifest_->getModule(mid);
        if (!desc) continue;
        std::string base_path = baseModuleSourceFile(*desc);
        newly_loaded_bases.insert(base_path);
        if (already_stamped_bases.count(base_path)) continue;
        auto [it, inserted] = stamps.try_emplace(base_path);
        if (!inserted) continue;
        it->second = makePreloadedEntry(*desc);
        const auto& s = it->second.active;
        stale |= s.size < 0 ||
                 std::pair(s.mtime_sec, s.mtime_nsec) >=
                     std::pair<int64_t, int64_t>(start_ts.tv_sec, start_ts.tv_nsec);
      }
    }
    {
      std::lock_guard<std::mutex> lock(preload_mu_);
      preload_raced_with_writer_ |= stale;
      preloaded_files_.reserve(preloaded_files_.size() + newly_loaded_bases.size());
      for (auto& kv : stamps) {
        if (!newly_loaded_bases.count(kv.second.base_path)) continue;
        if (already_stamped_bases.insert(kv.second.base_path).second) {
          preloaded_files_.push_back(std::move(kv.second));
        }
      }
    }

    spare_stubs_enabled_ = true;
    trampolines_->reserveSpareStubs(kSpareStubs);

    // pthread_join() returns slightly before the kernel drops the thread from
    // /proc/self/task, which callers check before fork().
    for (int i = 0; i < 1000 && countProcessThreads() > threads_before; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    st.elapsed_ms = elapsedMs(t0);
    if (profile_enabled_ || cfg_.verbose) {
      std::fprintf(stderr,
                   "[llvmvm:warmset pid=%d] requested=%zu matched=%zu materialized=%zu "
                   "linked=%zu slots=%zu skipped=%zu total=%.1fms (compile=%.1f link=%.1f) "
                   "hits=%s compiled=%s\n",
                   static_cast<int>(::getpid()), st.requested_modules,
                   st.matched_modules, st.materialized_modules, st.linked_modules,
                   st.upgraded_slots, st.skipped_errors, st.elapsed_ms, compile_ms, link_ms,
                   formatTierCounts(tier_hits_).c_str(),
                   formatTierCounts(tier_compiles_).c_str());
    }
    return st;
  }

  bool scanPreloadedFiles(std::vector<StalePreloadedFile>* changes) const {
    std::lock_guard<std::mutex> lock(preload_mu_);
    if (preload_raced_with_writer_) {
      // A dependency was stamped too late to identify a consistent starting image.
      if (changes) changes->push_back({{}, {}, {}, true});
      return true;
    }
    const size_t n = preloaded_files_.size();
    constexpr size_t kBlock = 256;
    const size_t blocks = (n + kBlock - 1) / kBlock;
    // Preserve the fast early exit for callers that only need a yes/no answer. For
    // hotswap, collect per-block results so workers never mutate the same vector.
    std::vector<std::vector<StalePreloadedFile>> dirty(changes ? blocks : 0);
    std::atomic<bool> stale{false};
    parallelFor(blocks, n >= 1024 ? 8 : 1, [&](size_t b) {
      const size_t end = std::min(n, (b + 1) * kBlock);
      for (size_t i = b * kBlock; i < end; ++i) {
        if (!changes && stale.load(std::memory_order_relaxed)) break;
        const auto& entry = preloaded_files_[i];
        PreloadedFileStamp current;
        if (!entry.overlay_path.empty()) {
          current = PreloadedFileStamp::read(entry.overlay_path);
        }
        if (current.size < 0) {
          current = PreloadedFileStamp::read(entry.base_path);
        }
        if (entry.active.size >= 0 && current == entry.active) continue;
        stale.store(true, std::memory_order_relaxed);
        if (changes) {
          bool missing = entry.active.size < 0 || current.size < 0;
          std::string effective_path = current.path;
          dirty[b].push_back({std::move(effective_path), entry.active, std::move(current),
                              missing});
        }
      }
    });
    for (auto& block : dirty) {
      for (auto& change : block) changes->push_back(std::move(change));
    }
    return stale.load(std::memory_order_relaxed);
  }

  void updatePreloadedFileStamps(const std::vector<PreloadedFileStamp>& updated) {
    if (updated.empty()) return;
    std::unordered_map<std::string_view, const PreloadedFileStamp*> by_path;
    for (const auto& stamp : updated) {
      if (stamp.size >= 0) by_path[stamp.path] = &stamp;
    }
    std::lock_guard<std::mutex> lock(preload_mu_);
    for (auto& entry : preloaded_files_) {
      const PreloadedFileStamp* matched = nullptr;
      if (auto it = by_path.find(entry.active.path); it != by_path.end()) {
        matched = it->second;
      } else if (!entry.overlay_path.empty()) {
        if (auto it = by_path.find(entry.overlay_path); it != by_path.end()) {
          matched = it->second;
        }
      }
      if (!matched) {
        if (auto it = by_path.find(entry.base_path); it != by_path.end()) {
          matched = it->second;
        }
      }
      if (matched) entry.active = *matched;
    }
  }

  std::optional<std::string> findModuleBySourcePath(std::string_view path,
                                                    uint32_t sub_module_index) const {
    if (path.empty()) return std::nullopt;
    std::error_code ec;
    auto abs_p = std::filesystem::absolute(std::filesystem::path(path), ec);
    const std::string norm = ec ? std::string(path) : abs_p.lexically_normal().string();
    std::lock_guard<std::mutex> lock(preload_mu_);
    for (const auto& entry : preloaded_files_) {
      if (entry.canonical_base_id.empty()) continue;
      if (entry.active.path == norm || entry.base_path == norm ||
          (!entry.overlay_path.empty() && entry.overlay_path == norm)) {
        return entry.canonical_base_id + "#" + std::to_string(sub_module_index);
      }
    }
    return std::nullopt;
  }

  void stampLoadedModules() {
    if (!manifest_ || !manifest_->isOpen()) return;
    std::vector<ModuleId> loaded;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state == ModLoadState::Loaded) loaded.push_back(mid);
      }
    }
    std::unordered_set<std::string> already_stamped;
    {
      std::lock_guard<std::mutex> lock(preload_mu_);
      already_stamped.reserve(preloaded_files_.size());
      for (const auto& entry : preloaded_files_) {
        already_stamped.insert(entry.base_path);
      }
    }
    std::vector<PreloadedFileEntry> to_add;
    for (ModuleId mid : loaded) {
      auto desc = manifest_->getModule(mid);
      if (!desc) continue;
      std::string base_path = baseModuleSourceFile(*desc);
      if (!already_stamped.insert(base_path).second) continue;
      to_add.push_back(makePreloadedEntry(*desc));
    }
    if (!to_add.empty()) {
      std::lock_guard<std::mutex> lock(preload_mu_);
      preloaded_files_.reserve(preloaded_files_.size() + to_add.size());
      for (auto& e : to_add) preloaded_files_.push_back(std::move(e));
    }
  }

  std::unordered_set<ModuleId> snapshotLoadedModuleIds() const {
    std::unordered_set<ModuleId> out;
    std::lock_guard<std::mutex> lock(mod_mu_);
    out.reserve(mod_states_.size());
    for (const auto& [mid, ms] : mod_states_) {
      if (ms.state == ModLoadState::Loaded) out.insert(mid);
    }
    return out;
  }

  WarmsetData exportWarmsetDelta(
      const std::unordered_set<ModuleId>& baseline_loaded,
      const std::function<bool(std::string_view)>& skip_file) const {
    WarmsetData ws;
    if (!manifest_ || !manifest_->isOpen()) return ws;
    std::vector<ModuleId> newly_loaded;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state == ModLoadState::Loaded && !baseline_loaded.count(mid)) {
          newly_loaded.push_back(mid);
        }
      }
    }
    if (newly_loaded.empty()) return ws;
    std::unordered_set<ModuleId> exported;
    for (ModuleId mid : newly_loaded) {
      auto desc = manifest_->getModule(mid);
      if (!desc || (skip_file && skip_file(desc->file_path))) continue;
      exported.insert(mid);
      ws.module_canonical_ids.push_back(std::move(desc->canonical_id));
    }
    if (exported.empty()) return ws;
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      for (size_t i = 0; i < lazy_slots_.size(); ++i) {
        const auto& info = lazy_slots_[i];
        if (info.canonical_name.empty() || info.implied_by_module ||
            !exported.count(info.module_id)) {
          continue;
        }
        void* target = trampolines_->getTarget(static_cast<SlotId>(i));
        if (target && !trampolines_->isLazyStub(target)) {
          ws.resolved_symbols.push_back(info.canonical_name.str());
        }
      }
    }
    for (auto* v : {&ws.module_canonical_ids, &ws.resolved_symbols}) {
      std::sort(v->begin(), v->end());
      v->erase(std::unique(v->begin(), v->end()), v->end());
    }
    return ws;
  }

  WarmsetData exportWarmset(
      const std::function<bool(std::string_view)>& skip_file) const {
    WarmsetData ws;
    if (!manifest_ || !manifest_->isOpen()) return ws;
    std::vector<ModuleId> loaded;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state == ModLoadState::Loaded) loaded.push_back(mid);
      }
    }
    std::unordered_set<ModuleId> exported;
    for (ModuleId mid : loaded) {
      auto desc = manifest_->getModule(mid);
      if (!desc || (skip_file && skip_file(desc->file_path))) continue;
      exported.insert(mid);
      ws.module_canonical_ids.push_back(std::move(desc->canonical_id));
    }
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      for (size_t i = 0; i < lazy_slots_.size(); ++i) {
        const auto& info = lazy_slots_[i];
        if (info.canonical_name.empty() || info.implied_by_module ||
            !exported.count(info.module_id)) {
          continue;
        }
        void* target = trampolines_->getTarget(static_cast<SlotId>(i));
        if (target && !trampolines_->isLazyStub(target)) {
          ws.resolved_symbols.push_back(info.canonical_name.str());
        }
      }
    }
    for (auto* v : {&ws.module_canonical_ids, &ws.resolved_symbols}) {
      std::sort(v->begin(), v->end());
      v->erase(std::unique(v->begin(), v->end()), v->end());
    }
    return ws;
  }

  std::unordered_set<std::string> snapshotInitializedGlobals(
      const std::string& mod_id,
      const std::unordered_map<std::string, void*>& preserved_globals) {
    hydrateModuleMetadata(mod_id);
    std::unordered_set<std::string> init_globals;
    init_globals.reserve(preserved_globals.size() + 32);
    for (const auto& [gname, _] : preserved_globals) {
      init_globals.insert(gname);
    }
    if (metadata_) {
      for (const auto& sym : metadata_->listModuleSymbols(mod_id)) {
        if (sym.kind == SymbolKind::GlobalVar || sym.kind == SymbolKind::TLS ||
            sym.kind == SymbolKind::VTable) {
          init_globals.insert(sym.mangled_name);
        }
      }
    }
    return init_globals;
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
  std::unique_ptr<CoalescedLinkGraphLayer> obj_layer_;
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

  // Declared after `es_` because it holds references into the session's SymbolStringPool.
  std::unique_ptr<SymbolRegistry> symbols_;

  // Synchronization & tracking
  //
  // Serializes every ExecutionSession::lookup(). Overlapping lookups queue on
  // ManifestDefGenerator, and ORC can resume a queued lookup while holding the session lock
  // (OL_applyQueryPhase1). With the in-place dispatcher that runs tryToGenerate() right there,
  // which takes sym_claim_mu_ and deadlocks against addPreparedLinkGraph() (sym_claim_mu_, then
  // session lock). With a single lookup at a time nothing ever queues. Module compilation and
  // parsing don't need this lock and stay parallel.
  std::recursive_mutex orc_lookup_mu_;
  pthread_rwlock_t fork_mu_ = PTHREAD_RWLOCK_INITIALIZER;
  mutable std::mutex mod_mu_;
  std::condition_variable mod_cv_;
  std::unordered_map<ModuleId, ModuleSlotState> mod_states_;

  struct LazySlotInfo {
    llvm::StringRef canonical_name;  // Points into sym_table_ (stable forever).
    ModuleId module_id = kInvalidModuleId;
    bool implied_by_module = false;  // See upgradeLinkedLazySlots().
  };

  mutable std::mutex lazy_mu_;
  std::vector<LazySlotInfo> lazy_slots_;

  mutable std::mutex sym_claim_mu_;
  llvm::StringMap<SymEntry> sym_table_;
  std::vector<std::string> alias_bodies_;

  std::unique_ptr<std::atomic<uint8_t>[]> mod_kind_cache_;
  size_t mod_kind_cache_size_ = 0;

  mutable std::mutex plugin_mu_;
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
  AtomicTierCounts tier_hits_;
  AtomicTierCounts tier_compiles_;
  std::atomic<uint64_t> symbols_resolved_{0};

  // Lazy `.meta` hydration state
  bool lazy_meta_enabled_ = false;
  mutable std::mutex deferred_meta_mu_;
  std::condition_variable deferred_meta_cv_;
  std::unordered_map<std::string, PendingDeferredMeta> deferred_meta_;
  std::atomic<size_t> deferred_meta_modules_{0};
  std::atomic<size_t> deferred_meta_symbols_{0};
  std::mutex deferred_cb_mu_;
  std::function<void(size_t, size_t)> deferred_count_cb_;

  // Warmset preload state & resolved overlay directories
  mutable std::mutex preload_mu_;
  std::vector<PreloadedFileEntry> preloaded_files_;
  bool preload_raced_with_writer_ = false;
  std::string abs_base_dir_;
  std::string abs_overlay_dir_;

  // Sets up everything needed to find, read and compile modules.
  void initCodegen() {
    // Use FastISel (O0) on cold cache misses when using default `--opt=1` so newly rebuilt
    // objects compile ~3.5x faster while still hitting all existing warm O1 cache entries.
    // Explicit `--opt=2`/`--opt=3` or `LLVMVM_COLD_OPT=0..3` overrides this.
    cold_opt_level_ = (cfg_.codegen_opt_level == 1) ? 0 : cfg_.codegen_opt_level;
    if (const char* cenv = std::getenv("LLVMVM_COLD_OPT")) {
      if (cenv[0] >= '0' && cenv[0] <= '3' && cenv[1] == '\0') {
        cold_opt_level_ = static_cast<uint8_t>(cenv[0] - '0');
      }
    }
    // Prewarmed code beats what `--opt=1` and `--opt=2` ask for, but `--opt=0` is for
    // debugging and `--opt=3` asks for more.
    lookup_tiers_.clear();
    const char* no_post_link = std::getenv("LLVMVM_NO_POSTLINK_CACHE");
    if ((cfg_.codegen_opt_level == 1 || cfg_.codegen_opt_level == 2) &&
        !(no_post_link && std::string_view(no_post_link) == "1")) {
      lookup_tiers_.push_back(kPostLinkTier);
    }
    lookup_tiers_.push_back(CodegenTier{cfg_.codegen_opt_level});
    if (cold_opt_level_ != cfg_.codegen_opt_level) {
      lookup_tiers_.push_back(CodegenTier{cold_opt_level_});
    }

    initLlvmX86TargetOnce();
    target_triple_ = llvm::sys::getProcessTriple();
    target_cpu_ = llvm::sys::getHostCPUName().str();
    if (target_cpu_.empty() || target_cpu_ == "generic") {
      target_cpu_ = "x86-64";
    }

    if (!cfg_.manifest_path.empty()) {
      int64_t mt = getFileMtimeNs(cfg_.manifest_path);
      if (mt > 0) manifest_mtime_ns_ = mt;
    }
    if (!cfg_.obj_overlay_dir.empty()) {
      std::error_code ec;
      auto ov = std::filesystem::absolute(cfg_.obj_overlay_dir, ec);
      abs_overlay_dir_ = ec ? cfg_.obj_overlay_dir : ov.lexically_normal().string();
    }
    if (manifest_ && manifest_->isOpen()) {
      std::string_view base = manifest_->baseDir();
      if (!base.empty()) {
        std::error_code ec;
        auto bp = std::filesystem::absolute(std::filesystem::path(base), ec);
        abs_base_dir_ = ec ? std::string(base) : bp.lexically_normal().string();
      }
      native_elf_tls_symbols_ = manifest_->getNativeTlsSymbols();
    }
  }

  // FR-021 build-overlapped warmset preload fence & safe manifest reload helpers.
  bool isModuleExcluded(ModuleId mid) const {
    if (!has_excluded_dirty_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(exclude_mu_);
    return excluded_dirty_modules_.contains(mid);
  }

  bool isModuleCleanVerified(ModuleId mid) const {
    std::lock_guard<std::mutex> lock(exclude_mu_);
    return clean_verified_modules_.contains(mid);
  }

  void addExcludedModule(ModuleId mid) {
    std::lock_guard<std::mutex> lock(exclude_mu_);
    clean_verified_modules_.erase(mid);
    excluded_dirty_modules_.insert(mid);
    has_excluded_dirty_.store(true, std::memory_order_release);
  }

  // Memoized BFS over transitive non-function dependencies (vtable/RTTI/global/TLS/custom
  // sections/native ELF) starting from `root_mid`. Never holds exclude_mu_ or mod_mu_ across
  // I/O or codegen. Backtracks witness paths into excluded_dirty_modules_ on any dirty hit,
  // or memoizes the entire closed clean component into clean_verified_modules_.
  Error checkTransitiveDirtyExclusion(
      ModuleId root_mid,
      const std::string& root_canonical_id,
      const llvm::DenseMap<llvm::StringRef, llvm::jitlink::Symbol*>& root_exts,
      llvm::ArrayRef<llvm::StringRef> root_weak_defs) {
    if (!has_excluded_dirty_.load(std::memory_order_acquire) ||
        root_mid == kInvalidModuleId || !manifest_ || !manifest_->isOpen()) {
      return Error::success();
    }
    if (isModuleExcluded(root_mid)) {
      return Error::make(ErrorCode::Unsupported, "module excluded by dirty fence");
    }
    if (isModuleCleanVerified(root_mid)) {
      return Error::success();
    }

    const bool allow_lazy_stubs =
        cfg_.tier_policy == TierPolicy::Tier1Only &&
        cfg_.interpret_filter_regex.empty();

    std::unordered_map<ModuleId, ModuleId> parent;
    parent[root_mid] = kInvalidModuleId;
    std::deque<ModuleId> queue;
    std::vector<ModuleId> visited_order;
    visited_order.push_back(root_mid);

    auto markWitnessPathExcluded = [&](ModuleId tail) {
      ModuleId cur = tail;
      while (cur != kInvalidModuleId) {
        addExcludedModule(cur);
        auto pit = parent.find(cur);
        cur = (pit == parent.end()) ? kInvalidModuleId : pit->second;
      }
    };

    auto considerDep = [&](ModuleId cur_mid, ModuleId dep_mid, std::string_view reason) -> Error {
      if (dep_mid == cur_mid || dep_mid == kInvalidModuleId) return Error::success();
      if (isModuleExcluded(dep_mid)) {
        markWitnessPathExcluded(cur_mid);
        return Error::make(ErrorCode::Unsupported,
                           "deferred module '" + root_canonical_id +
                               "' (transitive non-function dep '" + std::string(reason) +
                               "' on excluded dirty module)");
      }
      if (isModuleAlreadyLoaded(dep_mid) || isModuleCleanVerified(dep_mid) ||
          parent.contains(dep_mid)) {
        return Error::success();
      }
      parent[dep_mid] = cur_mid;
      queue.push_back(dep_mid);
      visited_order.push_back(dep_mid);
      return Error::success();
    };

    auto inspectExtSym = [&](ModuleId cur_mid, std::string_view sv) -> Error {
      if (sv.empty()) return Error::success();
      if (shims_ && shims_->lookupRuntimeShim(sv)) return Error::success();

      if (sv.starts_with("__emutls_v.") || sv.starts_with("__emutls_t.")) {
        std::string_view orig = sv.substr(11);
        if (auto mres = manifest_->lookupSymbol(orig)) {
          return considerDep(cur_mid, mres->module_id, sv);
        }
        return Error::success();
      }

      if (sv.starts_with("__start_") || sv.starts_with("__stop_")) {
        std::string_view sec = sv.starts_with("__start_") ? sv.substr(8) : sv.substr(7);
        for (ModuleId smid : manifest_->getCustomSectionModules(sec)) {
          if (auto err = considerDep(cur_mid, smid, sv); err) return err;
        }
        return Error::success();
      }

      std::string_view query = sv;
      size_t ver_pos = query.find("$llvmvm_v");
      const bool is_versioned = (ver_pos != std::string_view::npos);
      if (is_versioned) query = query.substr(0, ver_pos);

      if (auto mres = manifest_->lookupSymbol(query)) {
        if (mres->module_id == cur_mid) return Error::success();
        const bool is_lazy_eligible_fn =
            !is_versioned && allow_lazy_stubs &&
            (mres->kind == SymbolKind::Function ||
             (mres->kind == SymbolKind::Alias &&
              (mres->flags & index::kSymFlagFunction) != 0)) &&
            !isModuleNativeElf(mres->module_id);
        if (!is_lazy_eligible_fn) {
          return considerDep(cur_mid, mres->module_id, query);
        }
      }
      return Error::success();
    };

    for (const auto& [ext_name, ext_sym] : root_exts) {
      (void)ext_sym;
      if (auto err = inspectExtSym(root_mid, std::string_view(ext_name.data(), ext_name.size()));
          err) {
        return err;
      }
    }
    for (llvm::StringRef wname : root_weak_defs) {
      if (auto err = inspectExtSym(root_mid, std::string_view(wname.data(), wname.size()));
          err) {
        return err;
      }
    }

    while (!queue.empty()) {
      const ModuleId cur = queue.front();
      queue.pop_front();
      if (isModuleExcluded(cur)) {
        markWitnessPathExcluded(cur);
        return Error::make(ErrorCode::Unsupported,
                           "deferred module '" + root_canonical_id +
                               "' (transitive dep marked excluded)");
      }
      if (isModuleAlreadyLoaded(cur) || isModuleCleanVerified(cur)) continue;

      auto desc_opt = manifest_->getModule(cur);
      if (!desc_opt) {
        markWitnessPathExcluded(cur);
        return Error::make(ErrorCode::Unsupported,
                           "deferred module '" + root_canonical_id +
                               "' (missing manifest descriptor during dirty fence BFS)");
      }

      std::unique_ptr<llvm::MemoryBuffer> owned_buf;
      if (desc_opt->kind == index::ManifestModuleKind::NativeElf) {
        auto raw_res = readModuleRawBytes(*desc_opt);
        if (!raw_res.ok()) {
          markWitnessPathExcluded(cur);
          return Error::make(ErrorCode::Unsupported,
                             "deferred module '" + root_canonical_id +
                                 "' (failed reading transitive dep '" + desc_opt->canonical_id +
                                 "')");
        }
        owned_buf = std::move(raw_res.value());
      } else {
        if (auto hit = tryLoadCachedBitcodeFast(*desc_opt)) {
          owned_buf = std::move(hit->object_buffer);
        } else {
          auto comp_res = compileOrLoadCachedBitcode(*desc_opt);
          if (!comp_res.ok()) {
            markWitnessPathExcluded(cur);
            return Error::make(ErrorCode::Unsupported,
                               "deferred module '" + root_canonical_id +
                                   "' (failed compiling transitive dep '" +
                                   desc_opt->canonical_id + "')");
          }
          owned_buf = std::move(comp_res.value().object_buffer);
        }
      }

      auto obj_or_err = llvm::object::ObjectFile::createObjectFile(owned_buf->getMemBufferRef());
      if (!obj_or_err) {
        llvm::consumeError(obj_or_err.takeError());
        markWitnessPathExcluded(cur);
        return Error::make(ErrorCode::Unsupported,
                           "deferred module '" + root_canonical_id +
                               "' (failed inspecting ELF deps of '" + desc_opt->canonical_id +
                               "')");
      }

      for (const auto& sym : (*obj_or_err)->symbols()) {
        auto flags_or_err = sym.getFlags();
        if (!flags_or_err) {
          llvm::consumeError(flags_or_err.takeError());
          continue;
        }
        const uint32_t sflags = *flags_or_err;
        if ((sflags & llvm::object::BasicSymbolRef::SF_FormatSpecific) != 0) continue;
        const bool is_undef = (sflags & llvm::object::BasicSymbolRef::SF_Undefined) != 0;
        const bool is_weak_or_common_def =
            !is_undef &&
            (sflags & llvm::object::BasicSymbolRef::SF_Global) != 0 &&
            (sflags & (llvm::object::BasicSymbolRef::SF_Weak |
                       llvm::object::BasicSymbolRef::SF_Common)) != 0;
        if (!is_undef && !is_weak_or_common_def) continue;
        auto name_or_err = sym.getName();
        if (!name_or_err) {
          llvm::consumeError(name_or_err.takeError());
          continue;
        }
        if (name_or_err->empty()) continue;
        std::string_view sv(name_or_err->data(), name_or_err->size());
        if (is_weak_or_common_def &&
            (sv.starts_with("DW.ref.") || sv.find("$llvmvm_v") != std::string_view::npos)) {
          continue;
        }
        if (auto err = inspectExtSym(cur, sv); err) {
          return err;
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(exclude_mu_);
      for (ModuleId m : visited_order) {
        if (excluded_dirty_modules_.contains(m)) {
          clean_verified_modules_.erase(root_mid);
          excluded_dirty_modules_.insert(root_mid);
          has_excluded_dirty_.store(true, std::memory_order_release);
          return Error::make(ErrorCode::Unsupported,
                             "deferred module '" + root_canonical_id +
                                 "' (transitive dep concurrently excluded)");
        }
      }
      for (ModuleId m : visited_order) {
        clean_verified_modules_.insert(m);
      }
    }
    return Error::success();
  }

  size_t setExcludedDirtyObjects(const std::unordered_set<std::string>& dirty_rel_objs) {
    std::unordered_set<std::string> norm_dirty;
    norm_dirty.reserve(dirty_rel_objs.size());
    for (const auto& p : dirty_rel_objs) {
      std::string n = util::normalizePath(p);
      while (n.starts_with("./")) n.erase(0, 2);
      if (!n.empty()) norm_dirty.insert(std::move(n));
    }

    std::unordered_set<ModuleId> matched;
    if (manifest_ && manifest_->isOpen() && !norm_dirty.empty()) {
      const uint32_t mc = manifest_->moduleCount();
      for (uint32_t mid = 0; mid < mc; ++mid) {
        auto desc = manifest_->getModule(static_cast<ModuleId>(mid));
        if (!desc) continue;
        std::string abs_src = baseModuleSourceFile(*desc);
        std::string rel = abs_base_dir_.empty()
                              ? util::normalizePath(desc->file_path)
                              : util::makeRelativeIfUnder(abs_base_dir_, abs_src);
        while (rel.starts_with("./")) rel.erase(0, 2);
        if (norm_dirty.contains(rel)) {
          matched.insert(static_cast<ModuleId>(mid));
        }
      }
    }
    const size_t count = matched.size();
    {
      std::lock_guard<std::mutex> lock(exclude_mu_);
      excluded_dirty_modules_ = std::move(matched);
      clean_verified_modules_.clear();
      has_excluded_dirty_.store(!excluded_dirty_modules_.empty(), std::memory_order_release);
    }
    return count;
  }

  void clearExcludedDirtyObjects() {
    std::lock_guard<std::mutex> lock(exclude_mu_);
    excluded_dirty_modules_.clear();
    clean_verified_modules_.clear();
    has_excluded_dirty_.store(false, std::memory_order_release);
  }

  bool hasExcludedDirtyObjects() const {
    return has_excluded_dirty_.load(std::memory_order_acquire);
  }

  size_t excludedDirtyModuleCount() const {
    std::lock_guard<std::mutex> lock(exclude_mu_);
    return excluded_dirty_modules_.size();
  }

  Error reloadManifest(const index::ManifestReader* new_manifest,
                       const std::string& manifest_path) {
    if (!new_manifest || !new_manifest->isOpen()) {
      return Error::make(ErrorCode::InvalidArgument, "reloadManifest: new manifest is not open");
    }
    if (!manifest_ || !manifest_->isOpen()) {
      return Error::make(ErrorCode::InvalidArgument, "reloadManifest: no current manifest open");
    }

    // Collect every ModuleId already loaded or referenced by trampoline/symbol tables.
    std::unordered_set<ModuleId> referenced_mids;
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (const auto& [mid, ms] : mod_states_) {
        if (ms.state != ModLoadState::NotLoaded) referenced_mids.insert(mid);
      }
    }
    {
      std::lock_guard<std::mutex> lock(sym_claim_mu_);
      for (const auto& kv : sym_table_) {
        const auto& e = kv.second;
        if ((e.flags & kSymHasCanonTarget) != 0 && e.module_id != kInvalidModuleId) {
          referenced_mids.insert(e.module_id);
        }
      }
    }
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      for (const auto& ls : lazy_slots_) {
        if (ls.module_id != kInvalidModuleId) referenced_mids.insert(ls.module_id);
      }
    }

    const uint32_t new_mc = new_manifest->moduleCount();
    for (ModuleId mid : referenced_mids) {
      if (mid >= new_mc) {
        return Error::make(ErrorCode::IndexError,
                           "manifest_layout_changed: module count shrank below referenced ModuleId " +
                               std::to_string(mid));
      }
      auto old_desc = manifest_->getModule(mid);
      auto new_desc = new_manifest->getModule(mid);
      if (!old_desc || !new_desc || old_desc->canonical_id != new_desc->canonical_id) {
        return Error::make(
            ErrorCode::IndexError,
            "manifest_layout_changed: ModuleId " + std::to_string(mid) + " changed from '" +
                (old_desc ? old_desc->canonical_id : std::string()) + "' to '" +
                (new_desc ? new_desc->canonical_id : std::string()) + "'");
      }
    }

    // Compatible layout! Swap manifest pointer and refresh cached manifest tables.
    {
      std::lock_guard<std::mutex> lock(mod_mu_);
      for (auto it = mod_states_.begin(); it != mod_states_.end();) {
        if (it->second.state == ModLoadState::NotLoaded) {
          it = mod_states_.erase(it);
        } else {
          ++it;
        }
      }
    }

    manifest_ = new_manifest;
    if (!manifest_path.empty()) {
      int64_t mt = getFileMtimeNs(manifest_path);
      if (mt > 0) manifest_mtime_ns_ = mt;
    }
    std::string_view base = manifest_->baseDir();
    if (!base.empty()) {
      std::error_code ec;
      auto bp = std::filesystem::absolute(std::filesystem::path(base), ec);
      abs_base_dir_ = ec ? std::string(base) : bp.lexically_normal().string();
    }
    native_elf_tls_symbols_ = manifest_->getNativeTlsSymbols();
    if (new_mc > 0) {
      mod_kind_cache_ = std::make_unique<std::atomic<uint8_t>[]>(new_mc);
      mod_kind_cache_size_ = new_mc;
      for (uint32_t i = 0; i < new_mc; ++i) {
        mod_kind_cache_[i].store(0, std::memory_order_relaxed);
      }
    } else {
      mod_kind_cache_.reset();
      mod_kind_cache_size_ = 0;
    }
    // Refresh still-lazy trampoline slots in case a rebuilt dirty function moved between
    // split-LTO sub-modules (#0/#1) or translation units.
    {
      std::lock_guard<std::mutex> lock(lazy_mu_);
      for (size_t i = 0; i < lazy_slots_.size(); ++i) {
        auto& ls = lazy_slots_[i];
        if (ls.canonical_name.empty()) continue;
        if (!trampolines_->isLazyStub(trampolines_->getTarget(static_cast<SlotId>(i)))) {
          continue;
        }
        if (auto sres = manifest_->lookupSymbol(
                std::string_view(ls.canonical_name.data(), ls.canonical_name.size()))) {
          ls.module_id = sres->module_id;
        }
      }
    }
    clearExcludedDirtyObjects();
    return Error::success();
  }

  // Spare trampoline stubs kept ready for forked children once a warmset was preloaded.
  static constexpr uint32_t kSpareStubs = 64 * 1024;
  bool spare_stubs_enabled_ = false;
  DescendantModuleTracker* descendant_tracker_ = nullptr;
  DemandCompiler* demand_compiler_ = nullptr;
  static constexpr size_t kMaxPreloadSkipLogs = 10;
  static constexpr size_t kMaxPreloadOrcErrorLogs = 20;
  std::atomic<bool> in_preload_{false};
  std::atomic<size_t> preload_skip_logged_{0};
  std::atomic<size_t> preload_orc_err_logged_{0};

  mutable std::mutex exclude_mu_;
  std::unordered_set<ModuleId> excluded_dirty_modules_;
  std::unordered_set<ModuleId> clean_verified_modules_;
  std::atomic<bool> has_excluded_dirty_{false};

  // Manifest freshness, code generation tiers & profiling
  uint8_t cold_opt_level_ = 0;
  llvm::SmallVector<CodegenTier, 3> lookup_tiers_;  // Cache entries to try, best code first.
  int64_t manifest_mtime_ns_ = 0;
  bool profile_enabled_ = false;
  mutable ProfileCounters prof_;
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
  if (impl_ && impl_->profile_enabled_ &&
      (impl_->bitcode_modules_loaded_.load(std::memory_order_relaxed) > 0 ||
       impl_->native_elf_modules_loaded_.load(std::memory_order_relaxed) > 0)) {
    impl_->dumpProfile("exit");
  }
  JITEngine* expected = this;
  g_active_jit_engine.compare_exchange_strong(expected, nullptr,
                                              std::memory_order_acq_rel);
  if (impl_ && impl_->es_) {
    {
      std::lock_guard<std::mutex> dlock(impl_->deferred_meta_mu_);
      impl_->deferred_meta_.clear();
    }
    impl_->mem_mgr_ = nullptr;
    if (auto err = impl_->es_->endSession()) {
      llvm::consumeError(std::move(err));
    }
    impl_->symbols_.reset();
    {
      std::lock_guard<std::mutex> dlock(impl_->deferred_meta_mu_);
      impl_->deferred_meta_.clear();
    }
  }
}

Error JITEngine::initialize() {
  if (impl_->initialized_) return Error::success();
  if (!impl_->arena_ || !impl_->trampolines_) {
    return Error::make(ErrorCode::InvalidArgument,
                       "JITEngine::initialize requires VMArena and TrampolineTable");
  }

  if (const char* penv = std::getenv("LLVMVM_PROFILE")) {
    impl_->profile_enabled_ = (penv[0] == '1' && penv[1] == '\0');
  }
  if (const char* lenv = std::getenv("LLVMVM_LAZY_META")) {
    if (lenv[0] == '1' && lenv[1] == '\0') {
      impl_->lazy_meta_enabled_ = true;
    } else if (lenv[0] == '0' && lenv[1] == '\0') {
      impl_->lazy_meta_enabled_ = false;
    }
  }
  impl_->initCodegen();

  auto ssp = std::make_shared<llvm::orc::SymbolStringPool>();
  auto mem_mgr = std::make_unique<VMArenaJITLinkMemoryManager>(
      impl_->arena_, impl_->cfg_.enable_hugepages);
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
  impl_->es_->setErrorReporter([impl = impl_.get()](llvm::Error err) {
    std::string msg = llvmErrToString(std::move(err));
    if (!impl->cfg_.verbose) return;
    if (impl->in_preload_.load(std::memory_order_relaxed)) {
      const size_t idx =
          impl->preload_orc_err_logged_.fetch_add(1, std::memory_order_relaxed);
      if (idx >= Impl::kMaxPreloadOrcErrorLogs) return;
    }
    std::cerr << "[llvmvm:jit] ORC error: " << msg << "\n";
  });

  impl_->symbols_ = std::make_unique<SymbolRegistry>(
      reinterpret_cast<uint64_t>(impl_->arena_->jitSlabBase()), impl_->arena_->jitSlabSize(),
      impl_->trampolines_, [impl = impl_.get()](SlotId slot) { return impl->stubTarget(slot); });
  if (impl_->cfg_.enable_perf_map) impl_->symbols_->enablePerfMap();
  SymbolRegistry::setActive(impl_->symbols_.get());
  CrashHandler::setEngineBusyCheck([]() { return Impl::ForkReadGuard::tlsDepth() > 0; });

  impl_->obj_layer_ = std::make_unique<CoalescedLinkGraphLayer>(*impl_->es_);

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

  if (impl_->cfg_.enable_gdb_jit) {
    impl_->obj_layer_->setInputObjectProvider([impl = impl_.get()](llvm::StringRef graph_name) {
      std::lock_guard<std::mutex> lock(impl->plugin_mu_);
      auto it = impl->pending_graph_ctxs_.find(graph_name.str());
      return it != impl->pending_graph_ctxs_.end() && it->second->backing_buffer
                 ? it->second->backing_buffer->getMemBufferRef()
                 : llvm::MemoryBufferRef();
    });
    // Register modules without debug info too, so at least function names show up.
    llvm::Error err = llvm::Error::success();
    auto gdb_plugin = std::make_shared<llvm::orc::ELFDebugObjectPlugin>(
        *impl_->es_, /*RequireDebugSections=*/false, /*AutoRegisterCode=*/true, err);
    if (err) {
      std::cerr << "[llvmvm:jit] GDB JIT interface unavailable: "
                << llvmErrToString(std::move(err)) << "\n";
    } else {
      impl_->obj_layer_->addPlugin(std::move(gdb_plugin));
    }
  }

  impl_->guest_jd_ = &impl_->es_->createBareJITDylib("llvmvm.guest");

  // Populate external libraries from open manifest.
  if (impl_->manifest_ && impl_->manifest_->isOpen()) {
    const size_t mc = impl_->manifest_->moduleCount();
    if (mc > 0) {
      impl_->mod_kind_cache_ = std::make_unique<std::atomic<uint8_t>[]>(mc);
      impl_->mod_kind_cache_size_ = mc;
      for (size_t i = 0; i < mc; ++i) {
        impl_->mod_kind_cache_[i].store(0, std::memory_order_relaxed);
      }
    }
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

Error JITEngine::materializeConstructors(
    InitRunner* init_runner,
    const std::unordered_set<ModuleId>* allowed_ctor_modules) {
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
    if (allowed_ctor_modules && !allowed_ctor_modules->count(ce.module_id)) {
      continue;
    }
    if (seen.insert(ce.module_id).second) {
      unique_mods.push_back(ce.module_id);
    }
  }
  if (unique_mods.empty()) return Error::success();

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
    if (allowed_ctor_modules && !allowed_ctor_modules->count(ce.module_id)) {
      continue;
    }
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
      // Ensure local/deferred constructor functions have an armed trampoline slot so
      // `resolveGuestOrExternalSymbol` finds them via TrampolineTable without needing
      // every function's canonical symbol exported into guest_jd_.
      {
        std::lock_guard<std::mutex> lock(impl_->sym_claim_mu_);
        if (!impl_->trampolines_->lookupSlot(sym_name)) {
          (void)impl_->createOrGetLazyFunctionStubLocked(sym_name, ce.module_id);
        }
      }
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
    const std::unordered_map<std::string, void*>& preserved_globals,
    int8_t codegen_opt_level,
    SwapCompileTimings* timings_out) {
  if (!impl_->initialized_) {
    return Error::make(ErrorCode::InternalError, "JITEngine not initialized");
  }
  if (new_generation < 2) {
    return Error::make(ErrorCode::InvalidArgument,
                       "compileModuleForSwap requires new_generation >= 2");
  }
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);
  ScopedProfileNs prof_swap(impl_->profile_enabled_, impl_->prof_.swap_total_ns);
  auto t_total = SteadyClock::now();

  SwapCompileRequest req;
  req.input = input;
  req.new_generation = new_generation;
  req.preserved_globals = preserved_globals;
  req.codegen_opt_level = codegen_opt_level;

  const std::string mod_id =
      input.module_id.empty() ? input.bitcode_path : input.module_id;
  auto init_globals =
      impl_->snapshotInitializedGlobals(mod_id, preserved_globals);

  SwapCompileTimings local_timings;
  auto prep_res = impl_->prepareSwapObject(req, init_globals, &local_timings);
  if (!prep_res.ok()) return prep_res.error();

  auto linked_res = impl_->addPreparedSwapGraph(
      std::move(prep_res.value()), preserved_globals, &local_timings);
  if (!linked_res.ok()) return linked_res.error();

  auto art_res = impl_->finalizeLinkedSwap(
      std::move(linked_res.value()), &local_timings, t_total);
  if (timings_out) *timings_out = local_timings;
  return art_res;
}

std::vector<Result<hotswap::CompiledSwapArtifact>>
JITEngine::compileModulesForSwapBatch(
    const std::vector<SwapCompileRequest>& requests,
    std::vector<SwapCompileTimings>* timings_out,
    bool parallel) {
  std::vector<Result<hotswap::CompiledSwapArtifact>> results;
  if (requests.empty()) {
    if (timings_out) timings_out->clear();
    return results;
  }
  if (requests.size() == 1) {
    SwapCompileTimings t;
    const auto& r = requests[0];
    results.push_back(compileModuleForSwap(
        r.input, r.new_generation, r.preserved_globals, r.codegen_opt_level, &t));
    if (timings_out) *timings_out = {t};
    return results;
  }

  results.reserve(requests.size());
  if (!impl_->initialized_) {
    for (size_t i = 0; i < requests.size(); ++i) {
      results.push_back(
          Error::make(ErrorCode::InternalError, "JITEngine not initialized"));
    }
    if (timings_out) timings_out->assign(requests.size(), {});
    return results;
  }

  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);
  ScopedProfileNs prof_swap(impl_->profile_enabled_, impl_->prof_.swap_total_ns);
  const auto t_total = SteadyClock::now();
  const size_t n = requests.size();

  std::vector<SwapCompileTimings> timings(n);
  std::vector<std::unordered_set<std::string>> init_globals(n);
  std::vector<std::optional<Error>> errs(n);

  // 1. Validate generations, hydrate metadata, and snapshot initialized globals up front.
  for (size_t i = 0; i < n; ++i) {
    if (requests[i].new_generation < 2) {
      errs[i] = Error::make(ErrorCode::InvalidArgument,
                            "compileModulesForSwapBatch requires new_generation >= 2");
      continue;
    }
    const std::string mod_id = requests[i].input.module_id.empty()
                                   ? requests[i].input.bitcode_path
                                   : requests[i].input.module_id;
    init_globals[i] = impl_->snapshotInitializedGlobals(
        mod_id, requests[i].preserved_globals);
  }

  // 2. Run parse + metadata + IR passes + CodeGen + ELF normalization in parallel.
  std::vector<std::optional<Impl::PreparedSwapObject>> prepared(n);
  uint32_t num_threads = 1;
  if (parallel) {
    num_threads = impl_->cfg_.compile_threads;
    if (num_threads == 0) {
      unsigned hw = std::thread::hardware_concurrency();
      num_threads = std::min<uint32_t>(32, hw ? hw : 4);
    }
    num_threads = std::min<uint32_t>(num_threads, static_cast<uint32_t>(n));
  }
  if (num_threads > 1) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> threads;
    threads.reserve(num_threads);
    for (uint32_t t = 0; t < num_threads; ++t) {
      threads.emplace_back([&]() {
        while (true) {
          size_t i = next.fetch_add(1, std::memory_order_relaxed);
          if (i >= n) break;
          if (errs[i]) continue;
          auto res =
              impl_->prepareSwapObject(requests[i], init_globals[i], &timings[i]);
          if (!res.ok()) {
            errs[i] = res.error();
          } else {
            prepared[i] = std::move(res.value());
          }
        }
      });
    }
    for (auto& th : threads) th.join();
  } else {
    for (size_t i = 0; i < n; ++i) {
      if (errs[i]) continue;
      auto res =
          impl_->prepareSwapObject(requests[i], init_globals[i], &timings[i]);
      if (!res.ok()) {
        errs[i] = res.error();
      } else {
        prepared[i] = std::move(res.value());
      }
    }
  }

  bool any_prep_err = false;
  for (size_t i = 0; i < n; ++i) {
    if (errs[i] || !prepared[i]) {
      any_prep_err = true;
      break;
    }
  }
  if (any_prep_err) {
    for (size_t i = 0; i < n; ++i) {
      if (errs[i]) {
        results.push_back(*errs[i]);
      } else {
        results.push_back(Error::make(
            ErrorCode::CompileError,
            "compileModulesForSwapBatch aborted due to peer module error"));
      }
    }
    if (timings_out) *timings_out = std::move(timings);
    return results;
  }

  // 3. Add all LinkGraphs before probing symbols so mutually referencing new symbols
  //    introduced across modules in the same batch (e.g. split-LTO #0 <-> #1) resolve cleanly.
  std::vector<std::optional<Impl::LinkedSwapHandle>> linked(n);
  bool any_add_err = false;
  for (size_t i = 0; i < n; ++i) {
    auto res = impl_->addPreparedSwapGraph(
        std::move(*prepared[i]), requests[i].preserved_globals, &timings[i]);
    if (!res.ok()) {
      errs[i] = res.error();
      any_add_err = true;
      break;
    }
    linked[i] = std::move(res.value());
  }
  if (any_add_err) {
    for (size_t i = 0; i < n; ++i) {
      if (linked[i]) impl_->abandonLinkedSwap(*linked[i]);
      if (errs[i]) {
        results.push_back(*errs[i]);
      } else {
        results.push_back(Error::make(
            ErrorCode::LinkError,
            "compileModulesForSwapBatch aborted due to peer module link error"));
      }
    }
    if (timings_out) *timings_out = std::move(timings);
    return results;
  }

  // 4. Wait per-module for all winning symbols to reach SymbolState::Ready.
  bool any_finalize_err = false;
  for (size_t i = 0; i < n; ++i) {
    if (any_finalize_err) {
      if (linked[i]) impl_->abandonLinkedSwap(*linked[i]);
      results.push_back(Error::make(
          ErrorCode::LinkError,
          "compileModulesForSwapBatch aborted due to peer module finalize error"));
      continue;
    }
    auto res =
        impl_->finalizeLinkedSwap(std::move(*linked[i]), &timings[i], t_total);
    if (!res.ok()) any_finalize_err = true;
    results.push_back(std::move(res));
  }
  if (timings_out) *timings_out = std::move(timings);
  return results;
}

void JITEngine::setLazyMetadataHydration(bool enabled) {
  impl_->lazy_meta_enabled_ = enabled;
}

void JITEngine::setDeferredMetadataCountCallback(
    std::function<void(size_t extra_modules, size_t extra_symbols)> cb) {
  size_t mods = 0;
  size_t syms = 0;
  {
    std::lock_guard<std::mutex> cblock(impl_->deferred_cb_mu_);
    impl_->deferred_count_cb_ = std::move(cb);
    mods = impl_->deferred_meta_modules_.load(std::memory_order_acquire);
    syms = impl_->deferred_meta_symbols_.load(std::memory_order_acquire);
    if (impl_->deferred_count_cb_ && (mods > 0 || syms > 0)) {
      impl_->deferred_count_cb_(mods, syms);
    }
  }
}

void JITEngine::hydrateModuleMetadata(std::string_view module_or_source) {
  if (!impl_->initialized_) return;
  impl_->hydrateModuleMetadata(module_or_source);
}

void JITEngine::hydrateAllMetadata() {
  if (!impl_->initialized_) return;
  impl_->hydrateAllMetadata();
}

std::pair<size_t, size_t> JITEngine::deferredMetadataCounts() const {
  return {impl_->deferred_meta_modules_.load(std::memory_order_acquire),
          impl_->deferred_meta_symbols_.load(std::memory_order_acquire)};
}

WarmsetData JITEngine::exportWarmset(
    const std::function<bool(std::string_view file_path)>& skip_file) const {
  if (!impl_->initialized_) return {};
  return impl_->exportWarmset(skip_file);
}

std::unordered_set<ModuleId> JITEngine::snapshotLoadedModuleIds() const {
  if (!impl_->initialized_) return {};
  return impl_->snapshotLoadedModuleIds();
}

WarmsetData JITEngine::exportWarmsetDelta(
    const std::unordered_set<ModuleId>& baseline_loaded,
    const std::function<bool(std::string_view file_path)>& skip_file) const {
  if (!impl_->initialized_) return {};
  return impl_->exportWarmsetDelta(baseline_loaded, skip_file);
}

WarmsetPreloadStats JITEngine::preloadWarmset(const WarmsetData& ws) {
  if (!impl_->initialized_) return {};
  Impl::ForkReadGuard fork_guard(impl_->fork_mu_);
  return impl_->preloadWarmset(ws);
}

void JITEngine::stampLoadedModules() {
  if (!impl_->initialized_) return;
  impl_->stampLoadedModules();
}

bool JITEngine::hasStalePreloadedFiles() const {
  return impl_->scanPreloadedFiles(nullptr);
}

std::vector<StalePreloadedFile> JITEngine::collectStalePreloadedFiles() const {
  std::vector<StalePreloadedFile> changes;
  impl_->scanPreloadedFiles(&changes);
  return changes;
}

void JITEngine::updatePreloadedFileStamps(const std::vector<PreloadedFileStamp>& updated) {
  impl_->updatePreloadedFileStamps(updated);
}

std::optional<std::string> JITEngine::findModuleBySourcePath(
    std::string_view path,
    uint32_t sub_module_index) const {
  if (!impl_->initialized_) return std::nullopt;
  return impl_->findModuleBySourcePath(path, sub_module_index);
}

void JITEngine::reclaimResource(hotswap::GenerationResourceHandle handle) {
  impl_->reclaimResourceInternal(handle);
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
  impl_->claimSymLocked(llvm::StringRef(name.data(), name.size()));
  return Error::success();
}

void* JITEngine::resolveLazySlot(SlotId slot_id) {
  return impl_->resolveLazySlot(slot_id);
}

void JITEngine::lockForFork() {
  pthread_rwlock_wrlock(&impl_->fork_mu_);
  if (impl_->spare_stubs_enabled_ &&
      impl_->trampolines_->spareStubCount() < Impl::kSpareStubs / 2) {
    impl_->trampolines_->reserveSpareStubs(Impl::kSpareStubs);
  }
  impl_->symbols_->lockForFork();
}
void JITEngine::unlockAfterForkParent() {
  impl_->symbols_->unlockAfterForkParent();
  pthread_rwlock_unlock(&impl_->fork_mu_);
}
void JITEngine::unlockAfterForkChild() {
  // Re-initialize rwlock in child (only 1 thread exists right after fork(), and glibc
  // pthread_rwlock_t stores the parent writer TID so unlock() in child is invalid!).
  pthread_rwlock_init(&impl_->fork_mu_, nullptr);
  impl_->symbols_->unlockAfterForkChild();
  if (impl_->mem_mgr_) {
    impl_->mem_mgr_->reinitAfterForkChild();
  }
}

void JITEngine::dumpProfile(const char* tag) const { impl_->dumpProfile(tag); }

void JITEngine::setDemandCompiler(DemandCompiler* compiler) {
  impl_->demand_compiler_ = compiler;
}

size_t JITEngine::setExcludedDirtyObjects(const std::unordered_set<std::string>& dirty_rel_objs) {
  return impl_->setExcludedDirtyObjects(dirty_rel_objs);
}

void JITEngine::clearExcludedDirtyObjects() {
  impl_->clearExcludedDirtyObjects();
}

bool JITEngine::hasExcludedDirtyObjects() const {
  return impl_->hasExcludedDirtyObjects();
}

size_t JITEngine::excludedDirtyModuleCount() const {
  return impl_->excludedDirtyModuleCount();
}

Error JITEngine::reloadManifest(const index::ManifestReader* new_manifest,
                                const std::string& manifest_path) {
  return impl_->reloadManifest(new_manifest, manifest_path);
}

void JITEngine::setDescendantTracker(DescendantModuleTracker* tracker) {
  std::lock_guard<std::mutex> lock(impl_->mod_mu_);
  impl_->descendant_tracker_ = tracker;
}

std::vector<std::string> JITEngine::preloadedFilePaths() const {
  std::lock_guard<std::mutex> lock(impl_->preload_mu_);
  std::vector<std::string> paths;
  paths.reserve(impl_->preloaded_files_.size() * 2);
  for (const auto& entry : impl_->preloaded_files_) {
    paths.push_back(entry.base_path);
    if (!entry.overlay_path.empty()) paths.push_back(entry.overlay_path);
  }
  return paths;
}

Result<PrewarmCacheStats> JITEngine::prewarmObjectCache(const VMConfig& cfg,
                                                        const WarmsetData* ws,
                                                        const PrewarmCacheOptions& opts) {
  if (opts.opt_level != 1 && opts.opt_level != 2) {
    return Error::make(ErrorCode::InvalidArgument, "prewarm supports opt levels 1 and 2");
  }
  index::ManifestReader manifest;
  if (auto err = manifest.open(cfg.manifest_path); err) return err;
  ObjectCache cache(
      cfg.object_cache_dir.empty() ? defaultObjectCacheDir() : cfg.object_cache_dir);
  JITEngine engine(cfg, nullptr, &manifest, nullptr, nullptr, &cache, nullptr);
  engine.impl_->initCodegen();
  return engine.impl_->prewarmCache(ws, opts);
}

SymbolRegistry& JITEngine::symbols() const { return *impl_->symbols_; }

JITStats JITEngine::stats() const {
  JITStats st;
  st.bitcode_modules_loaded =
      impl_->bitcode_modules_loaded_.load(std::memory_order_relaxed);
  st.native_elf_modules_loaded =
      impl_->native_elf_modules_loaded_.load(std::memory_order_relaxed);
  st.cache_hits = impl_->cache_hits_.load(std::memory_order_relaxed);
  st.cache_misses = impl_->cache_misses_.load(std::memory_order_relaxed);
  st.cache_hits_by_tier = impl_->tier_hits_.load();
  st.compiled_by_tier = impl_->tier_compiles_.load();
  st.symbols_resolved =
      impl_->symbols_resolved_.load(std::memory_order_relaxed);
  st.deferred_meta_modules =
      impl_->deferred_meta_modules_.load(std::memory_order_relaxed);
  st.deferred_meta_symbols =
      impl_->deferred_meta_symbols_.load(std::memory_order_relaxed);
  return st;
}

}  // namespace llvmvm::jit
