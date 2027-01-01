#pragma once

#include <sys/types.h>

#include <string>

#include "llvmvm/core/config.h"

namespace llvmvm {

struct TestZygoteServerOptions {
  VMConfig vm_cfg;
  std::string socket_path;
  std::string warmset_path;
  pid_t parent_pid = 0;       // If > 0, arm PR_SET_PDEATHSIG(SIGTERM) & verify getppid()
  int idle_timeout_sec = 0;   // If > 0, exit cleanly after N seconds with 0 active workers
  bool exit_on_stale = false; // Stop accepting & exit once active workers drain after staleness
};

struct TestZygoteClientResult {
  bool delegated = false;  // true = worker executed on zygote; false = fall back locally
  bool signaled = false;   // true = worker terminated by signal_num
  int exit_code = 0;       // WEXITSTATUS when !signaled
  int signal_num = 0;      // WTERMSIG when signaled
};

// Runs the pre-main() COW fork-server (`llvmvm zygote ...`). Returns process exit code.
int runTestZygoteServer(const TestZygoteServerOptions& opts);

// Thin client stub invoked before VM initialization when LLVMVM_TEST_ZYGOTE_SOCK is set.
// Sends cwd, argv, environ, and stdio FDs (0/1/2 via SCM_RIGHTS) and waits for wait status.
TestZygoteClientResult runTestZygoteClient(const std::string& socket_path,
                                           int argc,
                                           char** argv);

// Polls until `socket_path` accepts connections, `zygote_pid` exits, or `timeout_ms` elapses.
bool waitForTestZygoteReady(pid_t zygote_pid,
                            const std::string& socket_path,
                            int timeout_ms = 120000);

}  // namespace llvmvm
