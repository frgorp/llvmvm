#pragma once

#include <setjmp.h>
#include <signal.h>

namespace llvmvm::jit {

// Prints a symbolized backtrace when a fatal signal is about to kill the process.
//
// Real handlers are installed for the crash signals, and guest sigaction()/signal() calls for them
// are recorded instead of reaching the kernel. A guest handler always runs first and with the
// semantics it asked for. Nothing is printed until the process is certain to die:
//   - Recoverable faults (e.g. WebAssembly guard pages) stay silent.
//   - Handlers that report the crash, then reset to SIG_DFL and re-raise (SA_RESETHAND,
//     Chromium, Rust) get the symbolized trace after their own output, when the signal is
//     delivered again.
//   - Handlers that end the process with _exit() get it just before the process exits.
//   - If the signal interrupted the JIT itself, the guest handler is skipped: it may need to link
//     code, which would deadlock on locks the interrupted thread holds.
class CrashHandler {
 public:
  static void install();
  static void uninstall();
  static bool installed();

  // Guest-visible replacements for sigaction() and signal().
  static int guestSigaction(int sig, const struct sigaction* act, struct sigaction* old);
  static sighandler_t guestSignal(int sig, sighandler_t handler);

  // Guest-visible replacements for _exit() and the longjmp() family.
  [[noreturn]] static void guestExit(int status);
  [[noreturn]] static void guestLongjmp(jmp_buf env, int value);

  // `busy` reports whether the calling thread is inside the JIT. Must be async-signal-safe.
  static void setEngineBusyCheck(bool (*busy)());

  // Hold across fork() so a child never inherits a locked signal table.
  static void lockForFork();
  static void unlockAfterFork();
};

}  // namespace llvmvm::jit
