#include "llvmvm/jit/crash_handler.h"

#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string_view>

#include "llvmvm/jit/symbol_registry.h"

namespace llvmvm::jit {

namespace {

// SIGTRAP is included because compilers and CHECK() macros abort with `int3`.
constexpr int kCrashSignals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
constexpr int kMaxFrames = 64;
constexpr size_t kAltStackSize = 128 * 1024;

std::atomic<bool> g_installed{false};
std::atomic<bool (*)()> g_engine_busy{nullptr};

// Where to resume if the guest crash handler running on this thread calls _exit(), or null. Points
// into the frame of onCrashSignal().
thread_local constinit sigjmp_buf* t_guest_exit = nullptr;
thread_local constinit int t_guest_exit_status = 0;
struct sigaction g_guest_actions[NSIG];  // What the guest believes is installed.

// Protects g_guest_actions. Blocks signals while held, so a handler on the same thread can't
// deadlock on it.
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
class ActionLock {
 public:
  ActionLock() {
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &saved_);
    while (g_lock.test_and_set(std::memory_order_acquire)) {}
  }
  ~ActionLock() {
    g_lock.clear(std::memory_order_release);
    pthread_sigmask(SIG_SETMASK, &saved_, nullptr);
  }
  ActionLock(const ActionLock&) = delete;
  ActionLock& operator=(const ActionLock&) = delete;

 private:
  sigset_t saved_;
};
sigset_t g_fork_saved_mask;

bool isCrashSignal(int sig) {
  return std::find(std::begin(kCrashSignals), std::end(kCrashSignals), sig) !=
         std::end(kCrashSignals);
}

pid_t currentTid() { return static_cast<pid_t>(::syscall(SYS_gettid)); }

// ----------------------------------------------------------------------------
// Backtrace output. Everything below runs inside a signal handler.
// ----------------------------------------------------------------------------

// Only one thread dumps at a time, so its working storage can be static.
std::atomic<pid_t> g_dumping_tid{0};
sigjmp_buf g_dump_recovery;
struct NativeFrame {
  uint64_t offset;
  char file[64];
};
struct Trace {
  uintptr_t pcs[kMaxFrames];
  NativeFrame native[kMaxFrames];
  int count;
  uintptr_t fault_pc;
  bool reached_fault;
  uintptr_t frame_pointer;  // RBP in the last recorded frame.
} g_trace;

class Line {
 public:
  Line& str(std::string_view s) {
    const size_t n = std::min(s.size(), sizeof(buf_) - len_);
    std::memcpy(buf_ + len_, s.data(), n);
    len_ += n;
    return *this;
  }
  Line& hex(uint64_t v, int min_digits = 1) {
    char tmp[16];
    int n = 0;
    for (; v || n < min_digits; v >>= 4) tmp[n++] = "0123456789abcdef"[v & 15];
    str("0x");
    while (n) str({&tmp[--n], 1});
    return *this;
  }
  Line& dec(uint64_t v) {
    char tmp[20];
    int n = 0;
    do tmp[n++] = static_cast<char>('0' + v % 10); while (v /= 10);
    while (n) str({&tmp[--n], 1});
    return *this;
  }
  void write() {
    for (size_t off = 0; off < len_;) {
      const ssize_t n = ::write(STDERR_FILENO, buf_ + off, len_ - off);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
    len_ = 0;
  }

 private:
  char buf_[1024];
  size_t len_ = 0;
};

_Unwind_Reason_Code collectFrame(struct _Unwind_Context* ctx, void*) {
  int ip_before_insn = 0;
  const uintptr_t ip = _Unwind_GetIPInfo(ctx, &ip_before_insn);
  constexpr int kDwarfRbp = 6;
  if (!g_trace.reached_fault) {  // Skip our own handler frames.
    if (ip != g_trace.fault_pc) return _URC_NO_REASON;
    g_trace.reached_fault = true;  // The caller recorded this frame already.
  } else {
    if (ip == 0 || g_trace.count == kMaxFrames) return _URC_END_OF_STACK;
    g_trace.pcs[g_trace.count++] = ip;
  }
  g_trace.frame_pointer = _Unwind_GetGR(ctx, kDwarfRbp);
  return _URC_NO_REASON;
}

void unwindFrom(uintptr_t pc) {
  g_trace.fault_pc = pc;
  g_trace.reached_fault = false;
  _Unwind_Backtrace(&collectFrame, nullptr);
}

bool isJitCode(uintptr_t pc) {
  SymbolRegistry* reg = SymbolRegistry::active();
  if (!reg) return false;
  SymbolRegistry::ReadGuard guard(*reg);
  SymbolRegistry::Match m;
  return reg->lookupAsyncSignalSafe(pc, guard, &m);
}

// Labels frames outside JIT code as `<file>+<offset>`, from a single pass over /proc/self/maps.
// (dladdr() would take the dynamic loader's lock.)
void findNativeFrames() {
  static char buf[4096];
  const int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;  // E.g. denied by a sandbox.
  size_t have = 0;
  for (;;) {
    const ssize_t n = ::read(fd, buf + have, sizeof(buf) - have);
    if (n <= 0) break;
    have += static_cast<size_t>(n);
    std::string_view rest(buf, have);
    for (size_t nl; (nl = rest.find('\n')) != std::string_view::npos; rest.remove_prefix(nl + 1)) {
      std::string_view line = rest.substr(0, nl);
      auto hex = [&line]() {
        uint64_t v = 0;
        while (!line.empty()) {
          const char c = line.front();
          const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
          if (d < 0) break;
          v = v * 16 + static_cast<uint64_t>(d);
          line.remove_prefix(1);
        }
        if (!line.empty()) line.remove_prefix(1);  // Separator
        return v;
      };
      const uint64_t start = hex();
      const uint64_t end = hex();
      if (line.size() < 5) continue;
      line.remove_prefix(5);  // Permissions
      const uint64_t file_offset = hex();
      const size_t slash = line.rfind('/');
      const std::string_view file =
          slash == std::string_view::npos ? std::string_view() : line.substr(slash + 1);
      for (int i = 0; i < g_trace.count; ++i) {
        if (g_trace.pcs[i] < start || g_trace.pcs[i] >= end || file.empty()) continue;
        NativeFrame& f = g_trace.native[i];
        const size_t len = std::min(file.size(), sizeof(f.file) - 1);
        std::memcpy(f.file, file.data(), len);
        f.file[len] = '\0';
        f.offset = g_trace.pcs[i] - start + file_offset;
      }
    }
    have = rest.size();
    if (have == sizeof(buf)) have = 0;  // Overlong line: drop it.
    std::memmove(buf, rest.data(), have);
  }
  ::close(fd);
}

void printFrame(int i) {
  const uintptr_t pc = g_trace.pcs[i];
  Line line;
  line.str("#").dec(static_cast<uint64_t>(i)).str(" ").hex(pc, 12).str(" ");
  // A return address points past its call, which may be the next function if the call never
  // returns. Frame 0 is the exact faulting instruction.
  const uintptr_t lookup_pc = i == 0 ? pc : pc - 1;
  if (SymbolRegistry* reg = SymbolRegistry::active()) {
    SymbolRegistry::ReadGuard guard(*reg);
    SymbolRegistry::Match m;
    if (reg->lookupAsyncSignalSafe(lookup_pc, guard, &m)) {
      char name[512];
      line.str({name, demangleAsyncSignalSafe(m.symbol, name, sizeof(name))});
      line.str("+").hex(pc - m.start).str(" [").str(m.module).str("]");
      if (m.generation > 1) line.str(" (gen ").dec(m.generation).str(")");
      line.str("\n").write();
      return;
    }
  }
  const NativeFrame& f = g_trace.native[i];
  if (f.file[0]) {
    line.str(f.file).str("+").hex(f.offset);
  } else {
    line.str("<unknown>");
  }
  line.str("\n").write();
}

// Extends g_trace from the signal context as far as possible. Modifies the context's RIP, RSP, and
// RBP, which is how the unwinder is told where to start; dumpOnce() restores them.
void collectTrace(ucontext_t* uc) {
  greg_t* regs = uc->uc_mcontext.gregs;
  const auto moveTo = [regs](uintptr_t pc, uintptr_t sp, uintptr_t fp) {
    g_trace.pcs[g_trace.count++] = pc;
    regs[REG_RIP] = static_cast<greg_t>(pc);
    regs[REG_RSP] = static_cast<greg_t>(sp);
    regs[REG_RBP] = static_cast<greg_t>(fp);
  };
  std::memset(&g_trace, 0, sizeof(g_trace));
  const auto pc = static_cast<uintptr_t>(regs[REG_RIP]);
  const auto sp = static_cast<uintptr_t>(regs[REG_RSP]);
  const auto fp = static_cast<uintptr_t>(regs[REG_RBP]);
  g_trace.frame_pointer = fp;
  moveTo(pc, sp, fp);
  unwindFrom(pc);

  if (g_trace.count == 1 && !isJitCode(pc) && sp % 8 == 0) {
    // No unwind info for the faulting address, typically a call through a null or dangling
    // function pointer. Continue at the call site: its return address is on top of the stack.
    const uintptr_t ret = *reinterpret_cast<uintptr_t*>(sp);
    moveTo(ret, sp + 8, fp);
    unwindFrom(ret);
  }

  // Programs built without unwind tables (e.g. Chromium) usually keep frame pointers instead.
  // Step over each such JIT frame, then let the unwinder continue: libraries in between may have
  // unwind tables but no frame pointers.
  constexpr uintptr_t kMaxFrameSize = 16 * 1024 * 1024;
  while (g_trace.count < kMaxFrames) {
    const uintptr_t last = g_trace.pcs[g_trace.count - 1];
    const uintptr_t frame = g_trace.frame_pointer;
    if (!isJitCode(g_trace.count == 1 ? last : last - 1) || frame == 0 || frame % 8 != 0) break;
    const uintptr_t caller_frame = reinterpret_cast<uintptr_t*>(frame)[0];
    const uintptr_t ret = reinterpret_cast<uintptr_t*>(frame)[1];
    if (ret < 4096 || caller_frame <= frame || caller_frame - frame > kMaxFrameSize) break;
    g_trace.frame_pointer = caller_frame;
    moveTo(ret, frame + 2 * sizeof(uintptr_t), caller_frame);
    unwindFrom(ret);
  }
}

void printTrace(int sig) {
  Line header;
  header.str("[llvmvm] Symbolized JIT backtrace (signal ").dec(static_cast<uint64_t>(sig));
  header.str("):\n").write();
  findNativeFrames();
  for (int i = 0; i < g_trace.count; ++i) printFrame(i);
}

// Prints the backtrace once, even if several threads crash or the dump itself faults.
void dumpOnce(int sig, ucontext_t* uc) {
  const pid_t tid = currentTid();
  pid_t expected = 0;
  if (g_dumping_tid.compare_exchange_strong(expected, tid)) {
    static gregset_t saved_regs;
    std::memcpy(&saved_regs, &uc->uc_mcontext.gregs, sizeof(saved_regs));
    // A corrupt stack can make unwinding fault. Keep those signals deliverable, so that the
    // nested handler can jump back here and the frames found so far still get printed.
    sigset_t crash_signals;
    sigemptyset(&crash_signals);
    for (int s : kCrashSignals) sigaddset(&crash_signals, s);
    pthread_sigmask(SIG_UNBLOCK, &crash_signals, nullptr);
    if (sigsetjmp(g_dump_recovery, /*savemask=*/1) == 0) collectTrace(uc);
    if (sigsetjmp(g_dump_recovery, /*savemask=*/1) == 0) printTrace(sig);
    pthread_sigmask(SIG_BLOCK, &crash_signals, nullptr);
    std::memcpy(&uc->uc_mcontext.gregs, &saved_regs, sizeof(saved_regs));  // For the core dump
    g_dumping_tid.store(0);
  } else {
    // Another thread is crashing too, and is about to take the process down. Let it finish.
    for (int i = 0; i < 300 && g_dumping_tid.load() != 0; ++i) {
      struct timespec ts {0, 10 * 1000 * 1000};
      ::nanosleep(&ts, nullptr);
    }
  }
}

void onCrashSignal(int sig, siginfo_t* info, void* ctx);

// Installs the real handler for `sig` with the flags the guest asked for. Requires ActionLock.
void applyRealAction(int sig) {
  const struct sigaction& guest = g_guest_actions[sig];
  struct sigaction real {};
  if (guest.sa_handler == SIG_IGN) {
    real.sa_handler = SIG_IGN;
  } else {
    real.sa_sigaction = &onCrashSignal;
    if (guest.sa_handler == SIG_DFL) {
      real.sa_flags = SA_SIGINFO | SA_ONSTACK;
    } else {
      real.sa_flags = SA_SIGINFO | (guest.sa_flags & (SA_ONSTACK | SA_NODEFER | SA_RESTART));
      real.sa_mask = guest.sa_mask;
    }
  }
  ::sigaction(sig, &real, nullptr);
}

void onCrashSignal(int sig, siginfo_t* info, void* ctx) {
  const int saved_errno = errno;
  const pid_t tid = currentTid();
  if (g_dumping_tid.load() == tid) {
    siglongjmp(g_dump_recovery, 1);  // The dump itself faulted: give up on the rest of it.
  }

  auto* const uc = static_cast<ucontext_t*>(ctx);
  struct sigaction guest {};
  bool (*const busy)() = g_engine_busy.load();
  if (!busy || !busy()) {
    ActionLock lock;
    guest = g_guest_actions[sig];
    if (guest.sa_handler != SIG_DFL && (guest.sa_flags & SA_RESETHAND)) {
      // As the kernel does, reset before running the handler. If the handler turns out not to
      // have fixed the problem, the signal comes back here with SIG_DFL and is fatal.
      g_guest_actions[sig] = {};
      applyRealAction(sig);
    }
  }
  if (guest.sa_handler != SIG_DFL) {
    sigjmp_buf guest_exit;
    sigjmp_buf* const outer = t_guest_exit;
    if (sigsetjmp(guest_exit, /*savemask=*/0) != 0) {
      dumpOnce(sig, uc);
      ::_exit(t_guest_exit_status);
    }
    t_guest_exit = &guest_exit;
    errno = saved_errno;
    if (guest.sa_flags & SA_SIGINFO) {
      guest.sa_sigaction(sig, info, ctx);
    } else if (guest.sa_handler != SIG_IGN) {
      guest.sa_handler(sig);
    }
    t_guest_exit = outer;
    return;
  }

  dumpOnce(sig, uc);

  // Die from the original signal, so the exit status and core dump are unchanged. Returning is
  // not enough for signals that weren't raised by the interrupted instruction.
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  ::sigaction(sig, &dfl, nullptr);
  if (::syscall(SYS_rt_tgsigqueueinfo, ::getpid(), tid, sig, info) != 0) {
    ::syscall(SYS_tgkill, ::getpid(), tid, sig);
  }
  errno = saved_errno;
}

}  // namespace

bool CrashHandler::installed() { return g_installed.load(std::memory_order_acquire); }

void CrashHandler::install() {
  if (g_installed.exchange(true)) return;

  // The unwinder allocates on first use, which must not happen inside a signal handler.
  _Unwind_Backtrace([](struct _Unwind_Context*, void*) { return _URC_END_OF_STACK; }, nullptr);

  // Without an alternate stack, a stack overflow kills the process before any handler can run.
  stack_t current {};
  if (::sigaltstack(nullptr, &current) == 0 && (current.ss_flags & SS_DISABLE)) {
    void* mem = ::mmap(nullptr, kAltStackSize, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mem != MAP_FAILED) {
      stack_t alt {};
      alt.ss_sp = mem;
      alt.ss_size = kAltStackSize;
      if (::sigaltstack(&alt, nullptr) != 0) ::munmap(mem, kAltStackSize);
    }
  }

  ActionLock lock;
  for (int sig : kCrashSignals) {
    ::sigaction(sig, nullptr, &g_guest_actions[sig]);
    applyRealAction(sig);
  }
}

void CrashHandler::uninstall() {
  if (!g_installed.exchange(false)) return;
  ActionLock lock;
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  for (int sig : kCrashSignals) ::sigaction(sig, &dfl, nullptr);
}

int CrashHandler::guestSigaction(int sig, const struct sigaction* act, struct sigaction* old) {
  if (!installed() || !isCrashSignal(sig)) return ::sigaction(sig, act, old);
  struct sigaction next {};
  if (act) next = *act;
  struct sigaction prev;
  {
    ActionLock lock;
    prev = g_guest_actions[sig];
    if (act) {
      g_guest_actions[sig] = next;
      applyRealAction(sig);
    }
  }
  if (old) *old = prev;
  return 0;
}

sighandler_t CrashHandler::guestSignal(int sig, sighandler_t handler) {
  if (!installed() || !isCrashSignal(sig)) return ::signal(sig, handler);
  struct sigaction act {};
  act.sa_handler = handler;
  act.sa_flags = SA_RESTART;
  sigaddset(&act.sa_mask, sig);
  struct sigaction old {};
  guestSigaction(sig, &act, &old);
  return old.sa_handler;
}

void CrashHandler::guestExit(int status) {
  if (sigjmp_buf* target = t_guest_exit; target && installed()) {
    // Unwinding has to start at the signal frame: the unwinder may not get past the guest's
    // handler. So return to onCrashSignal() and dump from there.
    t_guest_exit = nullptr;
    t_guest_exit_status = status;
    siglongjmp(*target, 1);
  }
  ::_exit(status);
}

void CrashHandler::guestLongjmp(jmp_buf env, int value) {
  // The guest may be recovering by jumping out of its handler, which discards our frame too.
  t_guest_exit = nullptr;
  ::longjmp(env, value);
}

void CrashHandler::setEngineBusyCheck(bool (*busy)()) { g_engine_busy.store(busy); }

void CrashHandler::lockForFork() {
  sigset_t all;
  sigset_t saved;
  sigfillset(&all);
  pthread_sigmask(SIG_SETMASK, &all, &saved);
  while (g_lock.test_and_set(std::memory_order_acquire)) {}
  g_fork_saved_mask = saved;
}

void CrashHandler::unlockAfterFork() {
  const sigset_t saved = g_fork_saved_mask;
  g_lock.clear(std::memory_order_release);
  pthread_sigmask(SIG_SETMASK, &saved, nullptr);
}

}  // namespace llvmvm::jit
