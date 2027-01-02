#include "llvmvm/hotswap/hotswap_manager.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <regex>
#include <sstream>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_set>

namespace llvmvm::hotswap {

namespace {

// ---------------------------------------------------------------------------
// Async-signal-safe SIGRTMIN+5 stack sampler for quiescent reclamation
// ---------------------------------------------------------------------------
// Uses SIGRTMIN+5 (signal 39 on Linux), deliberately avoiding Chrome's
// SIGPIPE/SIGCHLD/SIGUSR1 and V8's SIGSEGV Wasm trap handler.
int quiescentScanSignal() {
  int sig = SIGRTMIN + 5;
  if (sig > SIGRTMAX) sig = SIGRTMAX;
  return sig;
}

struct VmaBounds {
  uintptr_t start;
  uintptr_t end;
};

constexpr size_t kMaxTrackedVmas = 4096;
constexpr size_t kMaxSampledPcs = 256;

struct SignalScanContext {
  VmaBounds readable_vmas[kMaxTrackedVmas];
  size_t vma_count = 0;

  uintptr_t pcs[kMaxSampledPcs];
  size_t pc_count = 0;
  std::atomic<int> done{0};
};

std::mutex g_scan_mutex;
SignalScanContext g_scan_ctx;

// Async-signal-safe lookup of the VMA containing `addr` from the pre-parsed snapshot.
bool findVmaForAddr(uintptr_t addr, uintptr_t* out_start, uintptr_t* out_end) {
  const size_t n = g_scan_ctx.vma_count;
  for (size_t i = 0; i < n; ++i) {
    if (addr >= g_scan_ctx.readable_vmas[i].start &&
        addr < g_scan_ctx.readable_vmas[i].end) {
      *out_start = g_scan_ctx.readable_vmas[i].start;
      *out_end = g_scan_ctx.readable_vmas[i].end;
      return true;
    }
  }
  return false;
}

void pushSampledPc(uintptr_t pc) {
  if (pc == 0) return;
  if (g_scan_ctx.pc_count < kMaxSampledPcs) {
    g_scan_ctx.pcs[g_scan_ctx.pc_count++] = pc;
  }
}

void quiescentSignalHandler(int /*sig*/, siginfo_t* /*info*/, void* uctx_raw) {
  if (uctx_raw) {
#if defined(__x86_64__)
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
    const uintptr_t rip = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    const uintptr_t rsp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]);
    uintptr_t rbp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RBP]);

    pushSampledPc(rip);

    uintptr_t vma_start = 0, vma_end = 0;
    if (findVmaForAddr(rsp, &vma_start, &vma_end)) {
      // Conservative scan of top 256 bytes above RSP for leaf/frameless functions.
      uintptr_t scan_end = rsp + 256;
      if (scan_end > vma_end) scan_end = vma_end;
      for (uintptr_t sp = (rsp & ~uintptr_t(7)); sp + 8 <= scan_end; sp += 8) {
        uintptr_t word = 0;
        std::memcpy(&word, reinterpret_cast<const void*>(sp), sizeof(word));
        pushSampledPc(word);
      }

      // Walk x86_64 frame-pointer chain (-fno-omit-frame-pointer), strictly bounded
      // within the verified stack VMA so corrupted/JIT-reused RBP can NEVER SIGSEGV!
      for (int depth = 0; depth < 128 && g_scan_ctx.pc_count < kMaxSampledPcs; ++depth) {
        if (rbp < rsp || rbp < vma_start || rbp + 16 > vma_end || (rbp & 7) != 0) {
          break;
        }
        uintptr_t next_rbp = 0;
        uintptr_t ret_addr = 0;
        std::memcpy(&next_rbp, reinterpret_cast<const void*>(rbp), sizeof(next_rbp));
        std::memcpy(&ret_addr, reinterpret_cast<const void*>(rbp + 8), sizeof(ret_addr));
        pushSampledPc(ret_addr);
        if (next_rbp <= rbp || (next_rbp - rbp) > (4ULL << 20)) {
          break;
        }
        rbp = next_rbp;
      }
    }
#endif
  }
  g_scan_ctx.done.store(1, std::memory_order_release);
}

void snapshotReadableVmas() {
  g_scan_ctx.vma_count = 0;
  std::ifstream maps("/proc/self/maps");
  std::string line;
  while (std::getline(maps, line) && g_scan_ctx.vma_count < kMaxTrackedVmas) {
    unsigned long long start = 0, end = 0;
    char perms[8] = {};
    if (std::sscanf(line.c_str(), "%llx-%llx %4s", &start, &end, perms) == 3) {
      if (perms[0] == 'r') {
        g_scan_ctx.readable_vmas[g_scan_ctx.vma_count++] = {
            static_cast<uintptr_t>(start), static_cast<uintptr_t>(end)};
      }
    }
  }
}

std::vector<pid_t> listOtherThreadIds() {
  std::vector<pid_t> tids;
  const pid_t self_tid = static_cast<pid_t>(syscall(SYS_gettid));
  DIR* dir = opendir("/proc/self/task");
  if (!dir) return tids;
  while (struct dirent* ent = readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    pid_t tid = static_cast<pid_t>(std::atoi(ent->d_name));
    if (tid > 0 && tid != self_tid) tids.push_back(tid);
  }
  closedir(dir);
  return tids;
}

bool rangesContainPc(const std::vector<CodeRange>& ranges, uintptr_t pc) {
  for (const auto& r : ranges) {
    if (pc >= r.start && pc < r.end) return true;
  }
  return false;
}

// Samples all other threads once via SIGRTMIN+5 and returns all observed PCs/return addresses.
// Returns false if any thread failed to respond within the safety deadline (conservative abort).
bool sampleAllThreadPcs(std::vector<uintptr_t>& out_pcs) {
  std::lock_guard<std::mutex> lock(g_scan_mutex);
  out_pcs.clear();

  // Also sample the current thread's own frame-pointer chain conservatively.
#if defined(__x86_64__)
  void* cur_fp = __builtin_frame_address(0);
  uintptr_t rbp = reinterpret_cast<uintptr_t>(cur_fp);
  snapshotReadableVmas();
  uintptr_t vma_start = 0, vma_end = 0;
  if (findVmaForAddr(rbp, &vma_start, &vma_end)) {
    for (int depth = 0; depth < 64; ++depth) {
      if (rbp < vma_start || rbp + 16 > vma_end || (rbp & 7) != 0) break;
      uintptr_t next_rbp = 0, ret_addr = 0;
      std::memcpy(&next_rbp, reinterpret_cast<const void*>(rbp), sizeof(next_rbp));
      std::memcpy(&ret_addr, reinterpret_cast<const void*>(rbp + 8), sizeof(ret_addr));
      if (ret_addr != 0) out_pcs.push_back(ret_addr);
      if (next_rbp <= rbp || (next_rbp - rbp) > (4ULL << 20)) break;
      rbp = next_rbp;
    }
  }
#else
  snapshotReadableVmas();
#endif

  auto tids = listOtherThreadIds();
  if (tids.empty()) {
    return true;
  }

  const int sig = quiescentScanSignal();
  struct sigaction sa {};
  struct sigaction old_sa {};
  sa.sa_sigaction = &quiescentSignalHandler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO | SA_RESTART;
  if (sigaction(sig, &sa, &old_sa) != 0) {
    return false;
  }

  const pid_t pid = getpid();
  bool all_ok = true;

  for (pid_t tid : tids) {
    g_scan_ctx.pc_count = 0;
    g_scan_ctx.done.store(0, std::memory_order_release);

    if (syscall(SYS_tgkill, pid, tid, sig) != 0) {
      if (errno == ESRCH) continue;  // Thread exited cleanly.
      all_ok = false;
      break;
    }

    // Wait up to ~10ms for the target thread's signal handler to record its PCs.
    bool got_reply = false;
    for (int attempt = 0; attempt < 200; ++attempt) {
      if (g_scan_ctx.done.load(std::memory_order_acquire) != 0) {
        got_reply = true;
        break;
      }
      struct timespec ts {0, 50'000};  // 50 us
      nanosleep(&ts, nullptr);
    }
    if (!got_reply) {
      all_ok = false;
      break;
    }
    for (size_t i = 0; i < g_scan_ctx.pc_count; ++i) {
      out_pcs.push_back(g_scan_ctx.pcs[i]);
    }
  }

  sigaction(sig, &old_sa, nullptr);
  return all_ok;
}

// Safely patches a single 64-bit vtable slot pointer, temporarily adding PROT_WRITE only if
// the page is currently read-only (never removing PROT_WRITE from a shared writable page).
void atomicPatchVtableSlot(void** slot_addr, void* new_target) {
  if (!slot_addr) return;
  const uintptr_t addr = reinterpret_cast<uintptr_t>(slot_addr);
  const uintptr_t page = addr & ~uintptr_t(4095);

  bool was_readonly = false;
  {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
      unsigned long long start = 0, end = 0;
      char perms[8] = {};
      if (std::sscanf(line.c_str(), "%llx-%llx %4s", &start, &end, perms) == 3) {
        if (addr >= start && addr < end) {
          was_readonly = (perms[1] != 'w');
          break;
        }
      }
    }
  }

  if (was_readonly) {
    mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ | PROT_WRITE);
  }
  __atomic_store_n(slot_addr, new_target, __ATOMIC_RELEASE);
  if (was_readonly) {
    mprotect(reinterpret_cast<void*>(page), 4096, PROT_READ);
  }
}

}  // namespace

// ===========================================================================
// EpochReclaimer
// ===========================================================================

EpochReclaimer::EpochReclaimer(ReclaimMode mode, size_t budget_bytes)
    : mode_(mode), budget_bytes_(budget_bytes) {}

EpochReclaimer::~EpochReclaimer() = default;

void EpochReclaimer::setReclaimCallback(ReclaimFn fn) {
  std::lock_guard<std::mutex> lock(mu_);
  reclaim_fn_ = std::move(fn);
}

void EpochReclaimer::setMode(ReclaimMode mode) {
  std::lock_guard<std::mutex> lock(mu_);
  mode_ = mode;
}

EpochReclaimer::Tier0FrameGuard::Tier0FrameGuard(EpochReclaimer* reclaimer,
                                                 GenerationResourceHandle handle)
    : reclaimer_(reclaimer), handle_(handle) {
  if (reclaimer_ && handle_ != kInvalidResourceHandle) {
    reclaimer_->enterTier0Frame(handle_);
  }
}

EpochReclaimer::Tier0FrameGuard::~Tier0FrameGuard() {
  if (reclaimer_ && handle_ != kInvalidResourceHandle) {
    reclaimer_->leaveTier0Frame(handle_);
  }
}

void EpochReclaimer::enterTier0Frame(GenerationResourceHandle handle) {
  if (handle == kInvalidResourceHandle) return;
  std::lock_guard<std::mutex> lock(tier0_mu_);
  auto [it, _] = tier0_active_.try_emplace(handle, 0u);
  it->second.fetch_add(1, std::memory_order_acq_rel);
}

void EpochReclaimer::leaveTier0Frame(GenerationResourceHandle handle) {
  if (handle == kInvalidResourceHandle) return;
  std::lock_guard<std::mutex> lock(tier0_mu_);
  auto it = tier0_active_.find(handle);
  if (it != tier0_active_.end()) {
    uint32_t prev = it->second.fetch_sub(1, std::memory_order_acq_rel);
    if (prev == 0) {
      // Defensive clamp against unbalanced leave.
      it->second.store(0, std::memory_order_release);
    }
  }
}

uint32_t EpochReclaimer::tier0ActiveCount(GenerationResourceHandle handle) const {
  if (handle == kInvalidResourceHandle) return 0;
  std::lock_guard<std::mutex> lock(tier0_mu_);
  auto it = tier0_active_.find(handle);
  if (it == tier0_active_.end()) return 0;
  return it->second.load(std::memory_order_acquire);
}

void EpochReclaimer::retire(RetiredGeneration gen) {
  bool should_reclaim = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    retired_.push_back(std::move(gen));
    if (mode_ == ReclaimMode::StackScan) {
      should_reclaim = true;
    } else if (budget_bytes_ > 0) {
      size_t total = 0;
      for (const auto& g : retired_) total += g.approx_bytes;
      if (total > budget_bytes_) should_reclaim = true;
    }
  }
  if (should_reclaim) {
    tryReclaim(false);
  }
}

std::optional<RetiredGeneration> EpochReclaimer::findGeneration(
    std::string_view module_id, GenerationId generation) const {
  std::lock_guard<std::mutex> lock(mu_);
  // Search from newest to oldest so generation == 0 returns the most recently retired snapshot.
  for (auto it = retired_.rbegin(); it != retired_.rend(); ++it) {
    if (it->module_id != module_id) continue;
    if (generation == 0 || it->generation == generation) {
      return *it;
    }
  }
  return std::nullopt;
}

std::optional<RetiredGeneration> EpochReclaimer::takeGeneration(
    std::string_view module_id, GenerationId generation) {
  std::lock_guard<std::mutex> lock(mu_);
  for (size_t idx = retired_.size(); idx > 0; --idx) {
    auto& entry = retired_[idx - 1];
    if (entry.module_id != module_id) continue;
    if (generation == 0 || entry.generation == generation) {
      RetiredGeneration out = std::move(entry);
      retired_.erase(retired_.begin() + static_cast<std::ptrdiff_t>(idx - 1));
      return out;
    }
  }
  return std::nullopt;
}

bool EpochReclaimer::isQuiescentUnsafe(const RetiredGeneration& gen) const {
  if (tier0ActiveCount(gen.resource_handle) > 0) {
    return false;
  }
  if (gen.code_ranges.empty()) {
    return true;
  }
  std::vector<uintptr_t> sampled_pcs;
  if (!sampleAllThreadPcs(sampled_pcs)) {
    return false;
  }
  for (uintptr_t pc : sampled_pcs) {
    if (rangesContainPc(gen.code_ranges, pc)) {
      return false;
    }
  }
  return true;
}

size_t EpochReclaimer::tryReclaim(bool force_scan) {
  std::vector<RetiredGeneration> snapshot;
  ReclaimFn cb;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (retired_.empty()) return 0;

    size_t total_bytes = 0;
    for (const auto& g : retired_) total_bytes += g.approx_bytes;

    if (mode_ == ReclaimMode::Pinned && !force_scan &&
        (budget_bytes_ == 0 || total_bytes <= budget_bytes_)) {
      return 0;
    }
    cb = reclaim_fn_;
  }

  // Perform a single SIGRTMIN+5 sample sweep across all threads for all candidate generations.
  std::vector<uintptr_t> sampled_pcs;
  bool scan_performed = false;
  bool scan_succeeded = true;

  std::vector<GenerationResourceHandle> handles_to_free;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (retired_.empty()) return 0;

    bool need_native_scan = false;
    for (const auto& g : retired_) {
      if (!g.code_ranges.empty()) {
        need_native_scan = true;
        break;
      }
    }
    if (need_native_scan) {
      scan_performed = true;
      scan_succeeded = sampleAllThreadPcs(sampled_pcs);
    }

    size_t remaining_bytes = 0;
    for (const auto& g : retired_) remaining_bytes += g.approx_bytes;

    std::vector<RetiredGeneration> kept;
    kept.reserve(retired_.size());

    for (auto& g : retired_) {
      // In Pinned mode triggered only by budget overflow (not force_scan), stop reclaiming
      // once retired bytes drop back within soft budget so recent generations remain pinned
      // for O(1) rollback!
      if (mode_ == ReclaimMode::Pinned && !force_scan && budget_bytes_ > 0 &&
          remaining_bytes <= budget_bytes_) {
        kept.push_back(std::move(g));
        continue;
      }

      if (tier0ActiveCount(g.resource_handle) > 0) {
        kept.push_back(std::move(g));
        continue;
      }

      bool native_busy = false;
      if (!g.code_ranges.empty()) {
        if (!scan_performed || !scan_succeeded) {
          native_busy = true;
        } else {
          for (uintptr_t pc : sampled_pcs) {
            if (rangesContainPc(g.code_ranges, pc)) {
              native_busy = true;
              break;
            }
          }
        }
      }

      if (native_busy) {
        kept.push_back(std::move(g));
        continue;
      }

      remaining_bytes = (remaining_bytes >= g.approx_bytes)
                            ? (remaining_bytes - g.approx_bytes)
                            : 0;
      if (g.resource_handle != kInvalidResourceHandle) {
        handles_to_free.push_back(g.resource_handle);
        std::lock_guard<std::mutex> tlock(tier0_mu_);
        tier0_active_.erase(g.resource_handle);
      }
    }

    const size_t reclaimed_count = retired_.size() - kept.size();
    retired_ = std::move(kept);
    cb = reclaim_fn_;

    // Invoke reclaim callback outside mu_ below.
    if (reclaimed_count == 0) return 0;
  }

  if (cb) {
    for (auto h : handles_to_free) {
      cb(h);
    }
  }
  return handles_to_free.size();
}

size_t EpochReclaimer::retiredCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return retired_.size();
}

size_t EpochReclaimer::retiredBytes() const {
  std::lock_guard<std::mutex> lock(mu_);
  size_t total = 0;
  for (const auto& g : retired_) total += g.approx_bytes;
  return total;
}

// ===========================================================================
// HotswapManager
// ===========================================================================

Result<std::vector<ModuleMetadataExtract>> ISwapBackend::inspectAllCandidateSubModules(
    const SwapModuleInput& input) {
  std::vector<ModuleMetadataExtract> out;
  auto first = inspectCandidateBitcode(input);
  if (!first.ok()) return first.error();
  out.push_back(std::move(first.value()));

  if (!input.pin_sub_module && input.sub_module_index == 0) {
    for (uint32_t sub_idx = 1; sub_idx < 8; ++sub_idx) {
      SwapModuleInput probe;
      probe.bitcode_path = input.bitcode_path;
      probe.sub_module_index = sub_idx;
      probe.pin_sub_module = true;
      auto sub = inspectCandidateBitcode(probe);
      if (!sub.ok()) {
        if (sub.error().code == ErrorCode::InvalidArgument ||
            sub.error().code == ErrorCode::NotFound) {
          break;
        }
        return sub.error();
      }
      out.push_back(std::move(sub.value()));
    }
  }
  return out;
}

std::vector<Result<CompiledSwapArtifact>> ISwapBackend::compileSwapCandidatesBatch(
    const std::vector<SwapCompileCandidateRequest>& requests,
    bool /*parallel*/) {
  std::vector<Result<CompiledSwapArtifact>> out;
  out.reserve(requests.size());
  for (const auto& req : requests) {
    out.push_back(compileSwapCandidate(
        req.input, req.new_generation, req.preserved_globals, req.target_tier));
    if (!out.back().ok()) break;
  }
  return out;
}

HotswapManager::HotswapManager(TrampolineTable* trampolines,
                               MetadataStore* metadata,
                               EpochReclaimer* reclaimer,
                               ISwapBackend* backend)
    : trampolines_(trampolines),
      metadata_(metadata),
      reclaimer_(reclaimer),
      backend_(backend) {}

SwapResult HotswapManager::swapModules(const std::vector<SwapModuleInput>& inputs,
                                       const SwapOptions& opts) {
  using Clock = std::chrono::steady_clock;
  auto elapsedMs = [](Clock::time_point start) -> double {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  };
  const auto t_total = Clock::now();

  SwapResult result;
  if (inputs.empty()) {
    result.error_message = "no modules provided to swap";
    return result;
  }
  if (!trampolines_ || !metadata_ || !reclaimer_ || !backend_) {
    result.error_message = "HotswapManager missing required subsystem pointer";
    return result;
  }

  std::lock_guard<std::mutex> lock(swap_mu_);

  for (const auto& in : inputs) {
    if (in.bitcode_path.empty()) {
      result.error_message = "empty bitcode_path in SwapModuleInput";
      return result;
    }
  }

  // Targeted per-TU hydration BEFORE resolving/inspecting so lazy .meta stores only load
  // the exact modules being swapped (never hydrating the entire process!).
  // Always hydrate `#1` alongside `#0` even when `pin_sub_module` is set: a candidate
  // recompiled with `-fno-split-lto-unit` merges `_ZTV*` vtables into `#0`, so live `#1`
  // must be hydrated to validate and preserve their addresses.
  for (const auto& in : inputs) {
    if (!in.module_id.empty()) {
      metadata_->hydrate(in.module_id);
      if (in.module_id.ends_with("#0")) {
        metadata_->hydrate(in.module_id.substr(0, in.module_id.size() - 2) + "#1");
      }
    }
  }

  struct StagedModule {
    SwapModuleInput resolved_input;
    ModuleMetadataExtract candidate_meta;
    GenerationId old_generation = 0;
    GenerationId new_generation = 2;
    std::unordered_map<std::string, void*> preserved_globals;
    CompiledSwapArtifact artifact;
    bool compiled = false;
    bool auto_expanded = false;
    bool validation_only = false;
    bool has_vtable_override_diff = false;
  };

  std::vector<StagedModule> staged;
  staged.reserve(inputs.size() * 2);
  std::unordered_set<std::string> batch_module_ids;

  auto resolveAndStage = [&](const SwapModuleInput& in,
                             ModuleMetadataExtract extract,
                             bool auto_expanded) -> std::string {
    StagedModule sm;
    sm.resolved_input = in;
    sm.candidate_meta = std::move(extract);
    sm.auto_expanded = auto_expanded;

    // Resolve canonical module_id against live MetadataStore.
    // When the caller explicitly pinned `in.module_id` (`--module <id>`), ONLY match by
    // exact/unique-suffix module ID — never fuzzy-match an unrelated TU via symbol overlap.
    std::optional<std::string> matched;
    if (!in.module_id.empty()) {
      matched = metadata_->resolveModuleId(in.module_id, "", {});
    } else {
      if (!sm.candidate_meta.provenance.source_file.empty()) {
        metadata_->hydrate(sm.candidate_meta.provenance.source_file);
      }
      matched = metadata_->resolveModuleId(
          sm.candidate_meta.provenance.module_id,
          sm.candidate_meta.provenance.source_file,
          sm.candidate_meta.symbols);
    }
    if (matched) {
      sm.resolved_input.module_id = *matched;
    } else if (!in.module_id.empty()) {
      sm.resolved_input.module_id = in.module_id;
    } else if (!sm.candidate_meta.provenance.module_id.empty()) {
      sm.resolved_input.module_id = sm.candidate_meta.provenance.module_id;
    } else {
      sm.resolved_input.module_id =
          in.bitcode_path + "#" + std::to_string(in.sub_module_index);
    }
    sm.candidate_meta.provenance.module_id = sm.resolved_input.module_id;
    metadata_->ensureModuleHydrated(sm.resolved_input.module_id);
    if (!auto_expanded && sm.resolved_input.module_id.ends_with("#0")) {
      std::string sibling = sm.resolved_input.module_id.substr(
                                0, sm.resolved_input.module_id.size() - 2) +
                            "#1";
      metadata_->ensureModuleHydrated(sibling);
    }

    if (auto existing_gen = metadata_->getModuleGeneration(sm.resolved_input.module_id)) {
      sm.old_generation = *existing_gen;
      sm.new_generation = std::max<GenerationId>(2, *existing_gen + 1);
    } else {
      sm.old_generation = 0;
      sm.new_generation = 2;
    }
    std::string resolved_id = sm.resolved_input.module_id;
    batch_module_ids.insert(resolved_id);
    staged.push_back(std::move(sm));
    return resolved_id;
  };

  // Phase 1: Parse & inspect candidate bitcode for ALL modules (in parallel when N > 1).
  // For `-fsplit-lto-unit` .o files (ThinLTO code in #0 + Regular LTO vtables in #1),
  // inspectAllCandidateSubModules() extracts all sub-modules in a single parse pass unless
  // the caller explicitly pinned `--sub-module`.
  const auto t_inspect = Clock::now();
  std::vector<std::optional<Result<std::vector<ModuleMetadataExtract>>>> inspect_results(
      inputs.size());
  auto inspectOne = [&](size_t idx) {
    const auto& in = inputs[idx];
    if (in.pin_sub_module || in.sub_module_index != 0) {
      auto single = backend_->inspectCandidateBitcode(in);
      if (!single.ok()) {
        inspect_results[idx].emplace(single.error());
      } else {
        std::vector<ModuleMetadataExtract> vec;
        vec.push_back(std::move(single.value()));
        inspect_results[idx].emplace(std::move(vec));
      }
    } else {
      inspect_results[idx].emplace(backend_->inspectAllCandidateSubModules(in));
    }
  };

  if (inputs.size() > 1) {
    const size_t nthreads = std::min<size_t>(
        inputs.size(), std::max<size_t>(1, std::thread::hardware_concurrency()));
    std::atomic<size_t> next_idx{0};
    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (size_t t = 0; t < nthreads; ++t) {
      workers.emplace_back([&]() {
        while (true) {
          size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
          if (idx >= inputs.size()) break;
          inspectOne(idx);
        }
      });
    }
    for (auto& w : workers) w.join();
  } else {
    inspectOne(0);
  }

  for (size_t i = 0; i < inputs.size(); ++i) {
    auto& res = *inspect_results[i];
    if (!res.ok() || res.value().empty()) {
      result.timings.inspect_ms = elapsedMs(t_inspect);
      result.timings.total_ms = elapsedMs(t_total);
      result.error_message = "failed to inspect '" + inputs[i].bitcode_path + "': " +
                             (res.ok() ? "no modules found" : res.error().message);
      return result;
    }
    auto& sub_mods = res.value();
    const std::string primary_mod_id =
        resolveAndStage(inputs[i], std::move(sub_mods[0]), /*auto_expanded=*/false);

    for (size_t s = 1; s < sub_mods.size(); ++s) {
      SwapModuleInput sub_in;
      sub_in.bitcode_path = inputs[i].bitcode_path;
      sub_in.sub_module_index = static_cast<uint32_t>(s);
      sub_in.pin_sub_module = true;
      if (primary_mod_id.ends_with("#0")) {
        std::string sibling =
            primary_mod_id.substr(0, primary_mod_id.size() - 2) + "#" + std::to_string(s);
        metadata_->hydrate(sibling);
        sub_in.module_id = std::move(sibling);
      }
      resolveAndStage(sub_in, std::move(sub_mods[s]), /*auto_expanded=*/true);
    }
  }
  result.timings.inspect_ms = elapsedMs(t_inspect);

  // Phase 2: Validate ALL candidates (including auto-expanded split-LTO #1 vtable modules)
  // against live MetadataStore before mutating any state.
  const auto t_validate = Clock::now();
  bool has_breaking = false;
  std::string first_breaking_detail;
  for (auto& sm : staged) {
    auto diffs = metadata_->validateSwapCandidate(sm.resolved_input.module_id, sm.candidate_meta);
    for (auto& d : diffs) {
      // Downgrade cross-module inlining warning if the inlining module is ALSO in this batch.
      if (d.category == "inlined_callee" && d.severity == CompatibilityDiff::Severity::Warning) {
        for (const auto& batch_mod : batch_module_ids) {
          if (batch_mod != sm.resolved_input.module_id &&
              d.detail.find("'" + batch_mod + "'") != std::string::npos) {
            d.severity = CompatibilityDiff::Severity::Info;
            d.detail += " (included in this atomic multi-module swap)";
            break;
          }
        }
      }
      if (d.category == "vtable" && d.severity == CompatibilityDiff::Severity::Info) {
        sm.has_vtable_override_diff = true;
      }
      // Allow mutable global state reset when --allow-state-reset is explicitly requested.
      if (opts.allow_state_reset && d.category == "global_layout" &&
          d.severity == CompatibilityDiff::Severity::Breaking) {
        d.severity = CompatibilityDiff::Severity::Warning;
        d.detail += " (permitted via --allow-state-reset)";
      }
      if (d.severity == CompatibilityDiff::Severity::Breaking) {
        has_breaking = true;
        if (first_breaking_detail.empty()) {
          first_breaking_detail = "[" + d.category + "] " + d.name + ": " + d.detail;
        }
      }
      result.diagnostics.push_back(std::move(d));
    }
  }
  result.timings.validate_ms = elapsedMs(t_validate);

  if (has_breaking && !opts.force_breaking) {
    result.timings.total_ms = elapsedMs(t_total);
    result.ok = false;
    result.error_message = "swap rejected due to ABI/layout incompatibility: " +
                           first_breaking_detail;
    return result;
  }

  // Phase 3: Collect preserved globals & compile ALL modules in the transaction
  // (concurrently across worker threads when swapping multiple Tier 1 modules).
  const auto t_compile = Clock::now();
  auto cleanupCompiled = [&]() {
    for (const auto& sm : staged) {
      if (sm.compiled && sm.artifact.resource_handle != kInvalidResourceHandle) {
        backend_->reclaimGeneration(sm.artifact.resource_handle);
      }
    }
  };

  std::vector<size_t> to_compile;
  to_compile.reserve(staged.size());
  for (size_t i = 0; i < staged.size(); ++i) {
    auto& sm = staged[i];
    sm.preserved_globals = metadata_->collectPreservedGlobals(
        sm.resolved_input.module_id, sm.candidate_meta, opts.allow_state_reset);

    // For auto-expanded split-LTO companion sub-modules (typically #1 holding only `_ZTV*`
    // vtables / `_ZTI*` RTTI), skip redundant JIT recompilation if there are no functions,
    // no ctors, every defined mutable global is preserved in place, and every defined
    // vtable/RTTI symbol already has a live address (e.g. an `-O0` swap may introduce an
    // abstract-base `_ZTV*` that `-O2` elided from gen 1 and `#0` now references!).
    if (sm.auto_expanded) {
      bool has_functions = false;
      bool has_unpreserved_symbol = false;
      for (const auto& sym : sm.candidate_meta.symbols) {
        if (sym.kind == SymbolKind::Function) {
          has_functions = true;
          break;
        }
        if (sm.preserved_globals.count(sym.mangled_name)) continue;
        const bool is_vtable_or_rtti =
            sym.kind == SymbolKind::VTable || sym.kind == SymbolKind::TypeInfo ||
            sym.mangled_name.starts_with("_ZTV") || sym.mangled_name.starts_with("_ZTI") ||
            sym.mangled_name.starts_with("_ZTS") || sym.mangled_name.starts_with("_ZTT") ||
            sym.mangled_name.starts_with("_ZTC");
        if (is_vtable_or_rtti) {
          auto live_sym = metadata_->getSymbol(sym.mangled_name);
          if (!live_sym.has_value() || live_sym->canonical_addr == nullptr) {
            has_unpreserved_symbol = true;
            break;
          }
        } else if (!sym.is_constant && sym.kind != SymbolKind::GlobalConst) {
          has_unpreserved_symbol = true;
          break;
        }
      }
      if (!has_functions && !has_unpreserved_symbol && sm.candidate_meta.ctors.empty()) {
        sm.validation_only = true;
        if (sm.has_vtable_override_diff) {
          sm.artifact.module_id = sm.resolved_input.module_id;
          sm.artifact.generation = sm.new_generation;
          sm.artifact.metadata = sm.candidate_meta;
          sm.artifact.metadata.provenance.generation = sm.new_generation;
        }
        continue;
      }
    }
    to_compile.push_back(i);
  }

  std::vector<SwapCompileCandidateRequest> batch_reqs;
  batch_reqs.reserve(to_compile.size());
  for (size_t idx : to_compile) {
    const auto& sm = staged[idx];
    SwapCompileCandidateRequest req;
    req.input = sm.resolved_input;
    req.new_generation = sm.new_generation;
    req.preserved_globals = sm.preserved_globals;
    req.target_tier = opts.target_tier;
    req.codegen_opt_level = opts.codegen_opt_level;
    batch_reqs.push_back(std::move(req));
  }

  const bool run_parallel =
      to_compile.size() > 1 && opts.parallel_compile &&
      (!opts.target_tier.has_value() || *opts.target_tier != Tier::Tier0Interp);
  std::vector<Result<CompiledSwapArtifact>> compile_results;
  if (!batch_reqs.empty()) {
    compile_results = backend_->compileSwapCandidatesBatch(batch_reqs, run_parallel);
  }

  std::string compile_err_msg;
  for (size_t pos = 0; pos < to_compile.size(); ++pos) {
    auto& sm = staged[to_compile[pos]];
    if (pos >= compile_results.size()) {
      if (compile_err_msg.empty()) {
        compile_err_msg = "swap backend returned incomplete compile batch results";
      }
      continue;
    }
    auto& comp_res = compile_results[pos];
    if (!comp_res.ok()) {
      if (compile_err_msg.empty()) {
        compile_err_msg = "failed to compile swap candidate '" +
                          sm.resolved_input.bitcode_path + "': " +
                          comp_res.error().message;
      }
      continue;
    }
    sm.artifact = std::move(comp_res.value());
    if (sm.artifact.module_id.empty()) {
      sm.artifact.module_id = sm.resolved_input.module_id;
    }
    if (sm.artifact.generation == 0) {
      sm.artifact.generation = sm.new_generation;
    }
    if (sm.artifact.metadata.provenance.module_id.empty()) {
      sm.artifact.metadata = sm.candidate_meta;
    }
    sm.artifact.metadata.provenance.module_id = sm.resolved_input.module_id;
    sm.artifact.metadata.provenance.generation = sm.new_generation;
    sm.compiled = true;

    // Accumulate fine-grained backend timings (if populated by JITEngine).
    result.timings.load_ms += sm.artifact.timings.load_ms;
    result.timings.meta_ms += sm.artifact.timings.meta_ms;
    result.timings.passes_ms += sm.artifact.timings.passes_ms;
    result.timings.codegen_ms += sm.artifact.timings.codegen_ms;
    result.timings.jitlink_ms += sm.artifact.timings.jitlink_ms;
    result.timings.lookup_ms += sm.artifact.timings.lookup_ms;
  }
  result.timings.compile_ms = elapsedMs(t_compile);

  if (!compile_err_msg.empty()) {
    cleanupCompiled();
    result.timings.total_ms = elapsedMs(t_total);
    result.ok = false;
    result.error_message = std::move(compile_err_msg);
    return result;
  }

  const auto t_commit = Clock::now();

  // Phase 4: Prepare slots, migration hooks, new constructors, and outgoing rollback snapshots.
  struct PendingSlotCommit {
    SlotId slot = kInvalidSlotId;
    void* new_impl_addr = nullptr;
    Tier tier = Tier::Tier1Jit;
    std::string symbol_name;
    std::string module_id;
    GenerationId generation = 1;
  };

  struct DeferredCtorEntry {
    std::string symbol_name;
    void (*raw_fn)() = nullptr;
  };

  std::vector<PendingSlotCommit> pending_commits;
  std::vector<std::pair<void**, void*>> pending_vtable_patches;
  std::vector<RetiredGeneration> pending_retirements;
  std::vector<DeferredCtorEntry> pending_deferred_ctors;

  for (auto& sm : staged) {
    if (sm.validation_only && !sm.has_vtable_override_diff) {
      continue;
    }
    const std::string& mod_id = sm.resolved_input.module_id;

    // 4a. Run any __llvmvm_migrate_<sym>(old_ptr, new_ptr) migration hooks before commit.
    for (const auto& [fn_name, fn_addr, _tier] : sm.artifact.compiled_functions) {
      constexpr std::string_view kMigPrefix = "__llvmvm_migrate_";
      if (!fn_name.starts_with(kMigPrefix) || !fn_addr) continue;
      std::string_view target_sym = std::string_view(fn_name).substr(kMigPrefix.size());
      auto old_sym = metadata_->getSymbol(target_sym);
      void* new_ptr = nullptr;
      for (const auto& s : sm.artifact.metadata.symbols) {
        if (s.mangled_name == target_sym) {
          new_ptr = s.canonical_addr;
          break;
        }
      }
      if (old_sym.has_value() && old_sym->canonical_addr != nullptr &&
          new_ptr != nullptr && old_sym->canonical_addr != new_ptr) {
        using MigrateFn = void (*)(void*, void*);
        reinterpret_cast<MigrateFn>(fn_addr)(old_sym->canonical_addr, new_ptr);
      }
    }

    // 4b. Execute newly introduced static constructors before exposing new code,
    //     or defer genuinely new ctors when swapping pre-main() (e.g. persistent zygote).
    if (opts.run_new_ctors) {
      for (auto ctor : sm.artifact.new_ctors) {
        if (ctor) ctor();
      }
    } else {
      for (auto ctor : sm.artifact.new_ctors) {
        if (!ctor) continue;
        bool had_existing_symbol = false;
        std::string ctor_sym;
        for (const auto& [fn_name, fn_addr, _tier] : sm.artifact.compiled_functions) {
          if (fn_addr == reinterpret_cast<void*>(ctor)) {
            if (ctor_sym.empty()) ctor_sym = fn_name;
            // Check MetadataStore (not TrampolineTable) because Phase 3 pre-allocates
            // trampoline slots for brand-new functions before Phase 4b runs, whereas
            // MetadataStore is only updated in Phase 5 after commit.
            if (metadata_->getSymbol(fn_name).has_value()) {
              had_existing_symbol = true;
              break;
            }
          }
        }
        // Existing gen-1 ctors are already registered in the manifest/MetadataStore, so
        // post-fork InitRunner invokes their gen >= 2 body automatically via the stub.
        // Only genuinely new ctors (absent from MetadataStore pre-commit) need deferred replay.
        if (had_existing_symbol) continue;
        pending_deferred_ctors.push_back({std::move(ctor_sym), ctor});
      }
    }

    // 4c. Snapshot existing live slots belonging to this module for O(1) rollback.
    RetiredGeneration outgoing;
    outgoing.module_id = mod_id;
    outgoing.generation = sm.old_generation;
    if (auto rit = active_resources_.find(mod_id); rit != active_resources_.end()) {
      outgoing.resource_handle = rit->second;
    }
    if (auto cit = active_code_ranges_.find(mod_id); cit != active_code_ranges_.end()) {
      outgoing.code_ranges = cit->second;
    }
    if (auto bit = active_bytes_.find(mod_id); bit != active_bytes_.end()) {
      outgoing.approx_bytes = bit->second;
    }

    std::unordered_set<SlotId> snapshotted_slots;
    if (sm.old_generation > 0) {
      for (const auto& sym : metadata_->listModuleSymbols(mod_id)) {
        if (sym.kind == SymbolKind::Function && sym.trampoline_slot != kInvalidSlotId) {
          void* cur_target = trampolines_->getTarget(sym.trampoline_slot);
          outgoing.slot_snapshot.emplace_back(sym.trampoline_slot, cur_target, sym.current_tier);
          snapshotted_slots.insert(sym.trampoline_slot);
          slot_to_symbol_[sym.trampoline_slot] = sym.mangled_name;
        }
      }
    }

    // 4d. Allocate slots for brand-new functions and queue atomic flips for existing ones.
    bool had_preexisting_lazy_slots = false;
    for (const auto& [sym_name, new_impl_addr, tier] : sm.artifact.compiled_functions) {
      if (!new_impl_addr) continue;
      auto existing_slot = trampolines_->lookupSlot(sym_name);
      if (existing_slot.has_value()) {
        const SlotId slot = *existing_slot;
        void* cur_target = trampolines_->getTarget(slot);
        if (!snapshotted_slots.count(slot) &&
            (sm.old_generation > 0 || trampolines_->isLazyStub(cur_target))) {
          Tier old_tier = Tier::Tier1Jit;
          if (auto old_sym = metadata_->getSymbol(sym_name)) {
            old_tier = old_sym->current_tier;
          }
          outgoing.slot_snapshot.emplace_back(slot, cur_target, old_tier);
          snapshotted_slots.insert(slot);
          if (sm.old_generation == 0 && trampolines_->isLazyStub(cur_target)) {
            had_preexisting_lazy_slots = true;
          }
        }
        slot_to_symbol_[slot] = sym_name;
        pending_commits.push_back(
            {slot, new_impl_addr, tier, sym_name, mod_id, sm.new_generation});
      } else {
        auto slot_res = trampolines_->getOrCreateSlot(sym_name, new_impl_addr);
        if (!slot_res.ok()) {
          cleanupCompiled();
          result.ok = false;
          result.error_message = "failed to allocate trampoline slot for '" + sym_name +
                                 "': " + slot_res.error().message;
          return result;
        }
        slot_to_symbol_[slot_res.value()] = sym_name;
        pending_commits.push_back(
            {slot_res.value(), new_impl_addr, tier, sym_name, mod_id, sm.new_generation});
      }
    }
    if (had_preexisting_lazy_slots && outgoing.generation == 0) {
      outgoing.generation = 1;
    }

    // 4e. Collect explicit vtable patches from backend + self-verified derived override patches.
    for (const auto& vp : sm.artifact.vtable_patches) {
      pending_vtable_patches.push_back(vp);
    }
    if (sm.artifact.vtable_patches.empty()) {
      for (const auto& cand_sym : sm.artifact.metadata.symbols) {
        if (cand_sym.kind != SymbolKind::VTable && !cand_sym.mangled_name.starts_with("_ZTV")) {
          continue;
        }
        auto live_vt = metadata_->getSymbol(cand_sym.mangled_name);
        if (!live_vt.has_value() || !live_vt->canonical_addr) continue;
        if (live_vt->vtable_slots.size() != cand_sym.vtable_slots.size()) continue;

        auto** vtable_words = static_cast<void**>(live_vt->canonical_addr);
        for (size_t i = 0; i < cand_sym.vtable_slots.size(); ++i) {
          if (live_vt->vtable_slots[i] == cand_sym.vtable_slots[i]) continue;
          auto old_slot_id = trampolines_->lookupSlot(live_vt->vtable_slots[i]);
          auto new_slot_id = trampolines_->lookupSlot(cand_sym.vtable_slots[i]);
          if (!old_slot_id.has_value() || !new_slot_id.has_value()) continue;
          void* old_stub = trampolines_->getStubAddr(*old_slot_id);
          void* new_stub = trampolines_->getStubAddr(*new_slot_id);
          // Self-verify slot index matches live vtable memory before patching!
          if (old_stub && new_stub && vtable_words[i] == old_stub) {
            pending_vtable_patches.emplace_back(&vtable_words[i], new_stub);
          }
        }
      }
    }

    // Keep vtable/RTTI-only auto-expanded companions (typically split-LTO `#1`) pinned
    // permanently so newly emitted `_ZTV*`/`_ZTI*` addresses can never dangle across
    // subsequent swaps or stack-scan reclamation.
    const bool pin_companion_data =
        sm.auto_expanded && sm.artifact.compiled_functions.empty();
    if (!sm.validation_only && !pin_companion_data &&
        (sm.old_generation > 0 || !outgoing.slot_snapshot.empty())) {
      pending_retirements.push_back(std::move(outgoing));
    }
  }

  // Phase 5: ATOMIC COMMIT — patch vtable overrides, flip all dispatch slots, advance epoch!
  for (const auto& [slot_addr, new_target] : pending_vtable_patches) {
    atomicPatchVtableSlot(slot_addr, new_target);
  }

  for (const auto& c : pending_commits) {
    trampolines_->setTarget(c.slot, c.new_impl_addr);
  }

  const EpochId new_epoch = reclaimer_->advanceEpoch();
  swap_count_.fetch_add(1, std::memory_order_acq_rel);

  // Update MetadataStore and active resource tracking.
  for (auto& sm : staged) {
    if (sm.validation_only && !sm.has_vtable_override_diff) {
      continue;
    }
    const std::string& mod_id = sm.resolved_input.module_id;
    metadata_->registerModule(sm.artifact.metadata);
    if (!sm.validation_only) {
      const bool pin_companion_data =
          sm.auto_expanded && sm.artifact.compiled_functions.empty();
      if (!pin_companion_data) {
        active_resources_[mod_id] = sm.artifact.resource_handle;
        active_code_ranges_[mod_id] = sm.artifact.code_ranges;
        active_bytes_[mod_id] = sm.artifact.approx_bytes;
      }
      result.swapped_modules.push_back(mod_id);
    }
  }

  for (const auto& c : pending_commits) {
    metadata_->updateSymbolBinding(c.symbol_name, c.slot, trampolines_->getStubAddr(c.slot),
                                   c.new_impl_addr, c.tier, c.generation);
    result.swapped_symbols.push_back(c.symbol_name);
  }

  // Expose deferred new constructors only after atomic commit succeeds. Prefer the
  // canonical trampoline stub so subsequent swaps/rollbacks automatically retarget them.
  if (!pending_deferred_ctors.empty()) {
    result.deferred_new_ctors.reserve(pending_deferred_ctors.size());
    for (const auto& dc : pending_deferred_ctors) {
      void (*fn)() = dc.raw_fn;
      if (!dc.symbol_name.empty()) {
        if (auto slot = trampolines_->lookupSlot(dc.symbol_name); slot.has_value()) {
          if (void* stub = trampolines_->getStubAddr(*slot)) {
            fn = reinterpret_cast<void (*)()>(stub);
          }
        }
      }
      if (fn) result.deferred_new_ctors.push_back(fn);
    }
  }

  // Retire outgoing generations (tagged with new_epoch so reclamation & O(1) rollback work).
  for (auto& out : pending_retirements) {
    out.retire_epoch = new_epoch;
    reclaimer_->retire(std::move(out));
  }

  result.timings.commit_ms = elapsedMs(t_commit);
  result.timings.total_ms = elapsedMs(t_total);
  result.ok = true;
  result.new_epoch = new_epoch;
  return result;
}

SwapResult HotswapManager::rollbackModule(const std::string& module_id,
                                          GenerationId target_generation) {
  using Clock = std::chrono::steady_clock;
  const auto t_start = Clock::now();
  SwapResult result;
  if (!trampolines_ || !metadata_ || !reclaimer_) {
    result.error_message = "HotswapManager missing required subsystem pointer";
    return result;
  }

  std::lock_guard<std::mutex> lock(swap_mu_);

  std::string resolved_id = module_id;
  if (auto matched = metadata_->resolveModuleId(module_id, "", {})) {
    resolved_id = *matched;
  }

  auto target_opt = reclaimer_->takeGeneration(resolved_id, target_generation);
  if (!target_opt.has_value()) {
    result.ok = false;
    result.error_message = "no pinned generation found for module '" + resolved_id +
                           "' (target_gen=" + std::to_string(target_generation) + ")";
    return result;
  }
  RetiredGeneration target = std::move(*target_opt);

  // Snapshot currently live generation so we retire it cleanly (and allow rolling forward again!).
  RetiredGeneration outgoing;
  outgoing.module_id = resolved_id;
  if (auto gen_opt = metadata_->getModuleGeneration(resolved_id)) {
    outgoing.generation = *gen_opt;
  }
  if (auto rit = active_resources_.find(resolved_id); rit != active_resources_.end()) {
    outgoing.resource_handle = rit->second;
  }
  if (auto cit = active_code_ranges_.find(resolved_id); cit != active_code_ranges_.end()) {
    outgoing.code_ranges = cit->second;
  }
  if (auto bit = active_bytes_.find(resolved_id); bit != active_bytes_.end()) {
    outgoing.approx_bytes = bit->second;
  }

  for (const auto& [slot, _addr, _tier] : target.slot_snapshot) {
    Tier cur_tier = Tier::Tier1Jit;
    if (auto sit = slot_to_symbol_.find(slot); sit != slot_to_symbol_.end()) {
      if (auto sym = metadata_->getSymbol(sit->second)) cur_tier = sym->current_tier;
    }
    outgoing.slot_snapshot.emplace_back(slot, trampolines_->getTarget(slot), cur_tier);
  }

  // O(1) atomic dispatch slot restoration!
  for (const auto& [slot, restored_addr, _tier] : target.slot_snapshot) {
    trampolines_->setTarget(slot, restored_addr);
  }

  const EpochId new_epoch = reclaimer_->advanceEpoch();
  swap_count_.fetch_add(1, std::memory_order_acq_rel);

  metadata_->setModuleGeneration(resolved_id, target.generation);
  for (const auto& [slot, restored_addr, restored_tier] : target.slot_snapshot) {
    if (auto sit = slot_to_symbol_.find(slot); sit != slot_to_symbol_.end()) {
      metadata_->updateSymbolBinding(sit->second, slot, trampolines_->getStubAddr(slot),
                                     restored_addr, restored_tier, target.generation);
      result.swapped_symbols.push_back(sit->second);
    }
  }

  active_resources_[resolved_id] = target.resource_handle;
  active_code_ranges_[resolved_id] = target.code_ranges;
  active_bytes_[resolved_id] = target.approx_bytes;

  if (outgoing.generation > 0) {
    outgoing.retire_epoch = new_epoch;
    reclaimer_->retire(std::move(outgoing));
  }

  const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t_start).count();
  result.timings.commit_ms = ms;
  result.timings.total_ms = ms;
  result.ok = true;
  result.new_epoch = new_epoch;
  result.swapped_modules.push_back(resolved_id);
  return result;
}

Result<size_t> HotswapManager::setTierForPattern(const std::string& symbol_regex,
                                                 Tier target_tier) {
  if (!trampolines_ || !metadata_ || !reclaimer_ || !backend_) {
    return Error::make(ErrorCode::InternalError, "HotswapManager not initialized");
  }
  std::regex pattern;
  try {
    pattern = std::regex(symbol_regex);
  } catch (const std::regex_error& e) {
    return Error::make(ErrorCode::InvalidArgument,
                       std::string("invalid symbol regex: ") + e.what());
  }

  std::lock_guard<std::mutex> lock(swap_mu_);

  struct PendingTierSwitch {
    std::string mangled_name;
    SlotId slot;
    void* new_impl_addr;
    GenerationId generation;
  };
  std::vector<PendingTierSwitch> switches;

  for (const auto& sym : metadata_->listAllSymbols()) {
    if (sym.kind != SymbolKind::Function) continue;
    bool matched = std::regex_search(sym.mangled_name, pattern);
    if (!matched) {
      if (!sym.demangled_name.empty()) {
        matched = std::regex_search(sym.demangled_name, pattern);
      } else if (sym.mangled_name.starts_with("_Z")) {
        matched = std::regex_search(demangleSymbol(sym.mangled_name), pattern);
      }
    }
    if (!matched) continue;

    auto slot_opt = (sym.trampoline_slot != kInvalidSlotId)
                        ? std::optional<SlotId>(sym.trampoline_slot)
                        : trampolines_->lookupSlot(sym.mangled_name);
    if (!slot_opt.has_value()) continue;

    auto impl_res = backend_->materializeSymbolForTier(sym.mangled_name, target_tier);
    if (!impl_res.ok()) {
      return Error::make(impl_res.error().code,
                         "failed to materialize '" + sym.mangled_name + "' for tier: " +
                             impl_res.error().message);
    }
    if (!impl_res.value()) continue;
    switches.push_back({sym.mangled_name, *slot_opt, impl_res.value(), sym.generation});
  }

  // Commit all tier switches atomically.
  for (const auto& sw : switches) {
    trampolines_->setTarget(sw.slot, sw.new_impl_addr);
    metadata_->updateSymbolBinding(sw.mangled_name, sw.slot, trampolines_->getStubAddr(sw.slot),
                                   sw.new_impl_addr, target_tier, sw.generation);
  }
  if (!switches.empty()) {
    reclaimer_->advanceEpoch();
  }
  return switches.size();
}

size_t HotswapManager::tryReclaim(bool force_scan) {
  return reclaimer_ ? reclaimer_->tryReclaim(force_scan) : 0;
}

}  // namespace llvmvm::hotswap
