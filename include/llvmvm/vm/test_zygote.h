#pragma once

#include <sys/types.h>

#include <string>
#include <vector>

#include "llvmvm/core/config.h"

namespace llvmvm {

struct TestZygoteServerOptions {
  VMConfig vm_cfg;
  std::string socket_path;
  std::string warmset_path;
  std::string save_warmset_path;  // Atomically persist the full warmset after growth.
  std::string exclude_dirty_path; // FR-021: TSV or newline list of dirty .o rel paths to fence
  std::vector<std::string> extra_warmset_paths;
  std::vector<std::string> warmset_dirs;  // Directories of `*.warmset` files to auto-merge
  pid_t parent_pid = 0;            // If > 0, arm PR_SET_PDEATHSIG(SIGTERM) & verify getppid()
  int idle_timeout_sec = 0;        // If > 0, exit cleanly after N seconds with 0 active workers
  bool exit_on_stale = false;      // Stop accepting & exit once active workers drain after staleness
  bool enable_control = false;     // Multiplex passive single-threaded ControlServer in poll() loop
  bool hotswap_on_stale = false;   // Auto-hotswap modified preloaded .o files in-place before fork()
  bool allow_subproc_roles = false; // Forward LLVMVM_SUBPROC_ZYGOTE_SOCK to forked children
  bool checkpoint_after_ctors = false;  // Run runtime-only ctors once before listen()/fork()
  bool learn_descendants = false;       // Track materializations across nested fork()s
  bool auto_grow_warmset = false;       // Absorb newly loaded modules from clean workers into zygote
  size_t auto_grow_min_modules = 25;    // Min new lazy modules in a worker to trigger auto-grow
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
