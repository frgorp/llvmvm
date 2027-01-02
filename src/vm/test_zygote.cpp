// Pre-main() COW fork-server (`llvmvm zygote`) and thin SCM_RIGHTS client stub.
#include "llvmvm/vm/test_zygote.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/jit/descendant_tracker.h"
#include "llvmvm/vm/vm.h"
#include "llvmvm/vm/zygote_fd_util.h"

extern char** environ;

namespace llvmvm {

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kMaxPayloadBytes = 16U * 1024U * 1024U;
constexpr uint8_t kStatusOk = 0;
constexpr uint8_t kStatusStale = 1;
constexpr uint8_t kStatusForkError = 2;
constexpr uint8_t kStatusStarted = 3;

bool sameFileStamp(const jit::PreloadedFileStamp& a, const jit::PreloadedFileStamp& b) {
  return a.mtime_sec == b.mtime_sec && a.mtime_nsec == b.mtime_nsec && a.size == b.size;
}

void clientTermHandler(int sig) {
  _exit(128 + sig);
}

// Relocates an internal FD out of 0/1/2 so closed stdio slots are never hijacked.
int moveFdAboveStdio(int fd) {
  if (fd < 0 || fd >= 3) return fd;
  int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  if (moved < 0) {
    close(fd);
    return -1;
  }
  close(fd);
  return moved;
}

// A directory watch catches rename-based rebuilds as well as in-place writes.
// Never use a timeout alone as proof of freshness: an unrelated worker may
// still be active when the next edit arrives.
class StaleWatch {
 public:
  StaleWatch() = default;
  StaleWatch(const StaleWatch&) = delete;
  StaleWatch& operator=(const StaleWatch&) = delete;
  ~StaleWatch() { reset(); }

  void reset() {
    if (fd_ >= 0) close(fd_);
    fd_ = -1;
    clean_ = false;
  }

  // Arm before scanning so an edit during the scan remains observable. Any
  // event (including overflow or a removed watch) requires a new full sweep.
  bool canReuse(jit::JITEngine& jit, bool active) {
    if (disabled_) return false;
    if (fd_ >= 0) {
      alignas(inotify_event) char events[4096];
      if (read(fd_, events, sizeof(events)) < 0 && errno == EAGAIN) {
        return active && clean_;
      }
      reset();
    }
    fd_ = moveFdAboveStdio(inotify_init1(IN_NONBLOCK | IN_CLOEXEC));
    if (fd_ < 0 || !watchDirectories(jit.preloadedFilePaths())) {
      reset();
      disabled_ = true;  // Unsupported or exhausted watch quota: exact scans only.
    }
    return false;
  }

  void setClean(bool clean) { clean_ = clean; }

 private:
  bool watchDirectories(const std::vector<std::string>& paths) {
    constexpr uint32_t mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                              IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF | IN_MODIFY |
                              IN_CLOSE_WRITE | IN_ATTRIB;
    std::unordered_set<std::string> watched;
    for (const auto& path : paths) {
      auto dir = std::filesystem::path(path).parent_path();
      while (watched.insert(dir.string()).second) {
        if (inotify_add_watch(fd_, dir.c_str(), mask) >= 0) break;
        // A missing overlay subtree is covered by its nearest existing ancestor.
        // Creation invalidates the watch set before the next scan.
        if (errno != ENOENT || dir.empty() || dir == dir.root_path()) return false;
        dir = dir.parent_path();
      }
    }
    return true;
  }

  int fd_ = -1;
  bool clean_ = false;
  bool disabled_ = false;
};

int countProcessThreads() {
  DIR* dir = opendir("/proc/self/task");
  if (!dir) return 1;
  int count = 0;
  while (struct dirent* ent = readdir(dir)) {
    if (ent->d_name[0] == '.') continue;
    ++count;
  }
  closedir(dir);
  return count;
}

std::unordered_set<int> listOpenNonStdioFds() {
  std::unordered_set<int> fds;
  DIR* dir = opendir("/proc/self/fd");
  if (!dir) return fds;
  const int dfd = dirfd(dir);
  while (struct dirent* ent = readdir(dir)) {
    if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
    int fd = std::atoi(ent->d_name);
    if (fd >= 3 && fd != dfd) fds.insert(fd);
  }
  closedir(dir);
  return fds;
}

bool waitForSingleThreaded(int max_wait_ms, int& out_threads) {
  const auto deadline = Clock::now() + std::chrono::milliseconds(max_wait_ms);
  while (true) {
    out_threads = countProcessThreads();
    if (out_threads <= 1) return true;
    if (Clock::now() >= deadline) return false;
    usleep(20000);
  }
}

bool writeAll(int fd, const void* buf, size_t len) {
  const auto* p = static_cast<const uint8_t*>(buf);
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool sendResponse(int fd, uint8_t status, int32_t wstatus) {
  uint8_t buf[5];
  buf[0] = status;
  std::memcpy(buf + 1, &wstatus, sizeof(wstatus));
  return writeAll(fd, buf, sizeof(buf));
}

bool readExactTimeout(int fd, void* buf, size_t len, Clock::time_point deadline) {
  auto* p = static_cast<uint8_t*>(buf);
  size_t off = 0;
  while (off < len) {
    auto now = Clock::now();
    if (now >= deadline) return false;
    int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    if (rem_ms <= 0) rem_ms = 1;
    struct pollfd pfd {fd, POLLIN, 0};
    int pr = poll(&pfd, 1, rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (pr == 0) return false;
    ssize_t n = recv(fd, p + off, len - off, 0);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

bool readExactBlocking(int fd, void* buf, size_t len) {
  auto* p = static_cast<uint8_t*>(buf);
  size_t off = 0;
  while (off < len) {
    ssize_t n = recv(fd, p + off, len - off, 0);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (n < 0 && errno == EINTR) {
      continue;
    } else {
      return false;
    }
  }
  return true;
}

void appendU32(std::vector<uint8_t>& out, uint32_t v) {
  uint8_t b[4];
  std::memcpy(b, &v, 4);
  out.insert(out.end(), b, b + 4);
}

void appendStr(std::vector<uint8_t>& out, std::string_view s) {
  appendU32(out, static_cast<uint32_t>(s.size()));
  out.insert(out.end(), reinterpret_cast<const uint8_t*>(s.data()),
             reinterpret_cast<const uint8_t*>(s.data() + s.size()));
}

bool readU32(const uint8_t* data, size_t size, size_t& off, uint32_t& out) {
  if (size - off < 4) return false;
  std::memcpy(&out, data + off, 4);
  off += 4;
  return true;
}

bool readStr(const uint8_t* data, size_t size, size_t& off, std::string& out) {
  uint32_t len = 0;
  if (!readU32(data, size, off, len)) return false;
  if (size - off < len) return false;
  out.assign(reinterpret_cast<const char*>(data + off), len);
  off += len;
  return true;
}

struct ClientRequest {
  std::string cwd;
  std::vector<std::string> argv;
  std::vector<std::string> envp;
  std::vector<InheritedFd> fds;

  void closeFds() { closeInheritedFds(fds); }
};

enum class RecvReqStatus {
  Ok,
  ProbeEof,
  Error,
};

RecvReqStatus recvClientRequest(int cfd, ClientRequest& req) {
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  struct pollfd pfd {cfd, POLLIN, 0};
  while (true) {
    auto now = Clock::now();
    if (now >= deadline) return RecvReqStatus::Error;
    int rem_ms = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    int pr = poll(&pfd, 1, std::max(1, rem_ms));
    if (pr < 0) {
      if (errno == EINTR) continue;
      return RecvReqStatus::Error;
    }
    if (pr == 0) return RecvReqStatus::Error;
    break;
  }

  uint8_t hdr_bytes[sizeof(ZygoteHeader)] = {};
  ssize_t n = 0;
  while (true) {
    n = recv(cfd, hdr_bytes, sizeof(hdr_bytes), 0);
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (n == 0) {
    // Readiness probe (connect + immediate close).
    return RecvReqStatus::ProbeEof;
  }
  if (n < 0) return RecvReqStatus::Error;

  if (static_cast<size_t>(n) < sizeof(hdr_bytes)) {
    if (!readExactTimeout(cfd, hdr_bytes + n, sizeof(hdr_bytes) - static_cast<size_t>(n),
                          deadline)) {
      return RecvReqStatus::Error;
    }
  }

  ZygoteHeader hdr;
  std::memcpy(&hdr, hdr_bytes, sizeof(hdr));
  if (std::memcmp(hdr.magic, kZygoteMagic, 4) != 0 ||
      hdr.payload_len == 0 || hdr.payload_len > kMaxPayloadBytes ||
      hdr.fd_count > kMaxZygoteFds) {
    return RecvReqStatus::Error;
  }

  if (!recvFdsChunked(cfd, hdr.fd_count, req.fds, deadline) ||
      req.fds.size() != hdr.fd_count) {
    req.closeFds();
    return RecvReqStatus::Error;
  }

  std::vector<uint8_t> payload(hdr.payload_len);
  if (!readExactTimeout(cfd, payload.data(), hdr.payload_len, deadline)) {
    req.closeFds();
    return RecvReqStatus::Error;
  }

  size_t off = 0;
  if (!readStr(payload.data(), payload.size(), off, req.cwd)) {
    req.closeFds();
    return RecvReqStatus::Error;
  }
  uint32_t argc = 0;
  if (!readU32(payload.data(), payload.size(), off, argc) || argc == 0 || argc > 65536) {
    req.closeFds();
    return RecvReqStatus::Error;
  }
  req.argv.resize(argc);
  for (uint32_t i = 0; i < argc; ++i) {
    if (!readStr(payload.data(), payload.size(), off, req.argv[i])) {
      req.closeFds();
      return RecvReqStatus::Error;
    }
  }
  uint32_t envc = 0;
  if (!readU32(payload.data(), payload.size(), off, envc) || envc > 65536) {
    req.closeFds();
    return RecvReqStatus::Error;
  }
  req.envp.resize(envc);
  for (uint32_t i = 0; i < envc; ++i) {
    if (!readStr(payload.data(), payload.size(), off, req.envp[i])) {
      req.closeFds();
      return RecvReqStatus::Error;
    }
  }
  for (uint32_t i = 0; i < hdr.fd_count; ++i) {
    uint32_t target_fd = 0;
    if (!readU32(payload.data(), payload.size(), off, target_fd) ||
        target_fd > static_cast<uint32_t>(INT32_MAX)) {
      req.closeFds();
      return RecvReqStatus::Error;
    }
    req.fds[i].target_fd = static_cast<int>(target_fd);
  }
  if (off != payload.size()) {
    req.closeFds();
    return RecvReqStatus::Error;
  }
  return RecvReqStatus::Ok;
}

bool isParentLauncherArgv(const std::vector<std::string>& argv) {
  for (size_t i = 1; i < argv.size(); ++i) {
    std::string_view a(argv[i]);
    if (a == "--single-process-tests" || a == "--gtest_list_tests" ||
        a == "--type" || a.starts_with("--type=")) {
      return false;
    }
  }
  return true;
}

void applyChildEnvironment(const std::vector<std::string>& envp,
                           const std::vector<std::string>& child_argv,
                           bool allow_subproc_roles,
                           const std::string& self_socket_path,
                           const std::string& control_socket_path) {
  clearenv();
  bool subproc_disabled = false;
  int launcher_depth = 0;
  std::string incoming_test_sock;
  for (const auto& kv : envp) {
    size_t eq = kv.find('=');
    if (eq == std::string::npos || eq == 0) continue;
    std::string key = kv.substr(0, eq);
    const char* val = kv.c_str() + eq + 1;
    if (key == "LLVMVM_TEST_ZYGOTE_SOCK") {
      incoming_test_sock = val;
      continue;
    }
    if (key == "LLVMVM_ZYGOTE_LAUNCHER_DEPTH") {
      launcher_depth = std::atoi(val);
      continue;
    }
    if (key == "LLVMVM_SUBPROC_ZYGOTE" && std::string_view(val) == "0") {
      subproc_disabled = true;
    }
    setenv(key.c_str(), val, 1);
  }
  unsetenv("LLVMVM_TEST_ZYGOTE_SOCK");
  unsetenv("LLVMVM_ZYGOTE_LAUNCHER_DEPTH");

  // FR-011: When delegating a top-level parent test launcher (not --single-process-tests,
  // not --gtest_list_tests, not --type=...), preserve LLVMVM_TEST_ZYGOTE_SOCK so the
  // launcher's child test workers delegate to the same persistent zygote. The depth guard
  // strictly bounds nesting to 1 so an unexpected self-exec can never recurse infinitely.
  if (isParentLauncherArgv(child_argv) && launcher_depth < 1 && !incoming_test_sock.empty()) {
    setenv("LLVMVM_TEST_ZYGOTE_SOCK", incoming_test_sock.c_str(), 1);
    setenv("LLVMVM_ZYGOTE_LAUNCHER_DEPTH", std::to_string(launcher_depth + 1).c_str(), 1);
    unsetenv("LLVMVM_GTEST_FILTER_HINT");
    for (size_t i = 1; i < child_argv.size(); ++i) {
      const std::string& arg = child_argv[i];
      if (arg.starts_with("--gtest_filter=")) {
        setenv("LLVMVM_GTEST_FILTER_HINT", arg.c_str() + 15, 1);
      } else if (arg == "--gtest_filter" && i + 1 < child_argv.size()) {
        setenv("LLVMVM_GTEST_FILTER_HINT", child_argv[++i].c_str(), 1);
      }
    }
  }

  if (!control_socket_path.empty()) {
    setenv("LLVMVM_CONTROL_SOCK", control_socket_path.c_str(), 0);
  }
  if (allow_subproc_roles && !subproc_disabled && !self_socket_path.empty()) {
    setenv("LLVMVM_SUBPROC_ZYGOTE_SOCK", self_socket_path.c_str(), 0);
  }
}

struct ActiveWorker {
  pid_t pid = -1;
  int client_fd = -1;
  std::optional<Clock::time_point> kill_deadline;
  std::string delta_warmset_path;
  std::unique_ptr<jit::DescendantModuleTracker> tracker;
};

}  // namespace

int runTestZygoteServer(const TestZygoteServerOptions& opts) {
  if (opts.socket_path.empty()) {
    std::cerr << "[llvmvm:zygote] error: --socket is required\n";
    return 2;
  }
  if (!opts.exclude_dirty_path.empty() && !opts.enable_control) {
    std::cerr << "[llvmvm:zygote] error: --exclude-dirty requires --control so "
                 "warmset-preload can clear the fence\n";
    return 2;
  }

  // Tie zygote lifetime strictly to parent process if --parent-pid was given.
  if (opts.parent_pid > 0) {
    (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
    if (getppid() != opts.parent_pid) {
      return 0;
    }
  }

  struct sockaddr_un addr {};
  if (opts.socket_path.size() >= sizeof(addr.sun_path)) {
    std::cerr << "[llvmvm:zygote] error: socket path exceeds Unix sun_path limit: "
              << opts.socket_path << "\n";
    return 2;
  }

  // Initialize VM in Standalone mode with ControlServer disabled so initialize() spawns
  // zero persistent threads and preloadWarmset() can use all CPU cores before joining them.
  VMConfig vm_cfg = opts.vm_cfg;
  vm_cfg.enable_control_server = false;
  vm_cfg.role = ProcessRole::Standalone;
  if (opts.checkpoint_after_ctors && vm_cfg.guest_argv.empty() &&
      !vm_cfg.virtual_exe_path.empty()) {
    vm_cfg.guest_argv.push_back(vm_cfg.virtual_exe_path);
  }

  LLVMVM vm(std::move(vm_cfg));
  if (auto err = vm.initialize(); err) {
    std::cerr << "[llvmvm:zygote] VM initialize failed: " << err.message << "\n";
    return 2;
  }

  // Optional FR-021 build-overlapped preload fence: exclude dirty objects before warmset
  // preload so untouched modules (~99%) load in parallel with a build and zero dirty bytes
  // are read until `warmset-preload --reload-manifest` clears the fence.
  if (!opts.exclude_dirty_path.empty()) {
    auto fence_res = vm.setExcludedDirtyObjectsFromFile(opts.exclude_dirty_path);
    if (!fence_res.ok()) {
      std::cerr << "[llvmvm:zygote] error: " << fence_res.error().message << "\n";
      return 2;
    }
    if (opts.vm_cfg.verbose) {
      std::cerr << "[llvmvm:zygote] armed --exclude-dirty fence from '"
                << opts.exclude_dirty_path << "' (" << fence_res.value()
                << " manifest module(s), active=" << (vm.isDirtyFenceActive() ? "yes" : "no")
                << ")\n";
    }
  }

  std::error_code ec;
  std::vector<std::string> warmset_paths;
  if (!opts.warmset_path.empty() && std::filesystem::exists(opts.warmset_path, ec)) {
    warmset_paths.push_back(opts.warmset_path);
  }
  for (const auto& extra : opts.extra_warmset_paths) {
    if (!extra.empty() && std::filesystem::exists(extra, ec)) {
      warmset_paths.push_back(extra);
    }
  }
  for (const auto& wdir : opts.warmset_dirs) {
    auto dir_files = listWarmsetFilesInDir(wdir);
    warmset_paths.insert(warmset_paths.end(), dir_files.begin(), dir_files.end());
  }
  if (!warmset_paths.empty()) {
    auto ws_res = vm.preloadWarmsetFiles(warmset_paths);
    if (!ws_res.ok()) {
      std::cerr << "[llvmvm:zygote] warning: warmset preload failed ("
                << ws_res.error().message << "); serving unpreloaded zygote\n";
    } else if (opts.vm_cfg.verbose) {
      const auto& s = ws_res.value();
      std::cerr << "[llvmvm:zygote] preloaded warmset (" << warmset_paths.size()
                << " file(s)): requested=" << s.requested_modules
                << " matched=" << s.matched_modules
                << " materialized=" << s.materialized_modules
                << " linked=" << s.linked_modules
                << " upgraded_slots=" << s.upgraded_slots
                << " excluded=" << s.excluded_modules
                << " skipped_errors=" << s.skipped_errors
                << " elapsed=" << s.elapsed_ms << "ms\n";
    }
  }

  // Optional FR-007b checkpoint: execute runtime-only static constructors once in the zygote
  // before listen()/fork(), verifying single-threaded & open-FD safety immediately after.
  // When --exclude-dirty is active, defer checkpointing until post-build top-up clears it.
  auto runCheckpoint = [&]() -> bool {
    const auto fds_before = listOpenNonStdioFds();
    if (auto ck_err = vm.runRuntimeConstructorsCheckpoint(); ck_err) {
      std::cerr << "[llvmvm:zygote] error: --checkpoint-after-ctors failed: "
                << ck_err.message << "\n";
      return false;
    }
    int ck_threads = 0;
    if (!waitForSingleThreaded(1000, ck_threads)) {
      std::cerr << "[llvmvm:zygote] error: refusing --checkpoint-after-ctors: runtime "
                   "constructors left "
                << ck_threads << " active threads (must be 1)\n";
      return false;
    }
    const auto fds_after = listOpenNonStdioFds();
    std::vector<int> new_fds;
    for (int fd : fds_after) {
      if (!fds_before.contains(fd)) new_fds.push_back(fd);
    }
    if (!new_fds.empty()) {
      std::cerr << "[llvmvm:zygote] warning: --checkpoint-after-ctors runtime constructors "
                   "left "
                << new_fds.size() << " non-stdio FD(s) open\n";
    }
    return true;
  };

  bool pending_checkpoint_after_ctors = opts.checkpoint_after_ctors;
  if (pending_checkpoint_after_ctors && !vm.isDirtyFenceActive()) {
    if (!runCheckpoint()) return 2;
    pending_checkpoint_after_ctors = false;
  }

  // Guarantee single-threaded state before listen()/fork() so child processes never deadlock.
  int thread_count = 0;
  if (!waitForSingleThreaded(1000, thread_count)) {
    std::cerr << "[llvmvm:zygote] error: refusing to fork with " << thread_count
              << " active threads (must be 1)\n";
    return 2;
  }

  if (opts.enable_control) {
    if (auto cerr = vm.startPassiveControlServer(); cerr) {
      std::cerr << "[llvmvm:zygote] error: passive control server failed: "
                << cerr.message << "\n";
      return 2;
    }
  }

  std::signal(SIGPIPE, SIG_IGN);

  sigset_t sig_mask;
  sigemptyset(&sig_mask);
  sigaddset(&sig_mask, SIGCHLD);
  sigaddset(&sig_mask, SIGTERM);
  sigaddset(&sig_mask, SIGINT);
  if (sigprocmask(SIG_BLOCK, &sig_mask, nullptr) != 0) {
    std::cerr << "[llvmvm:zygote] error: sigprocmask failed: " << std::strerror(errno) << "\n";
    return 2;
  }
  int sig_fd = moveFdAboveStdio(signalfd(-1, &sig_mask, SFD_NONBLOCK | SFD_CLOEXEC));
  if (sig_fd < 0) {
    std::cerr << "[llvmvm:zygote] error: signalfd failed: " << std::strerror(errno) << "\n";
    return 2;
  }

  // Re-check parent liveness after arming signalfd so no PDEATHSIG window is missed.
  if (opts.parent_pid > 0 && getppid() != opts.parent_pid) {
    vm.stopPassiveControlServer();
    close(sig_fd);
    return 0;
  }

  int listen_fd = moveFdAboveStdio(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (listen_fd < 0) {
    std::cerr << "[llvmvm:zygote] error: socket failed: " << std::strerror(errno) << "\n";
    vm.stopPassiveControlServer();
    close(sig_fd);
    return 2;
  }

  std::filesystem::path sock_p(opts.socket_path);
  if (!sock_p.parent_path().empty()) {
    std::filesystem::create_directories(sock_p.parent_path(), ec);
  }
  unlink(opts.socket_path.c_str());

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, opts.socket_path.c_str(), opts.socket_path.size() + 1);
  if (bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    std::cerr << "[llvmvm:zygote] error: bind(" << opts.socket_path
              << ") failed: " << std::strerror(errno) << "\n";
    vm.stopPassiveControlServer();
    close(listen_fd);
    close(sig_fd);
    return 2;
  }
  (void)chmod(opts.socket_path.c_str(), 0600);
  if (listen(listen_fd, 256) != 0) {
    std::cerr << "[llvmvm:zygote] error: listen failed: " << std::strerror(errno) << "\n";
    unlink(opts.socket_path.c_str());
    vm.stopPassiveControlServer();
    close(listen_fd);
    close(sig_fd);
    return 2;
  }

  // The atfork child hook clears the server's socket path before the worker runs.
  const std::string control_socket = vm.controlServer() ? vm.controlServer()->socketPath() : "";
  std::vector<ActiveWorker> workers;
  std::vector<std::string> pending_growth_files;
  std::unordered_set<ModuleId> pending_descendants;
  std::unordered_set<ModuleId> baseline_loaded_mods;
  StaleWatch stale_watch;
  const char* profile_env = std::getenv("LLVMVM_PROFILE");
  const bool profile = profile_env && std::string_view(profile_env) == "1";
  if (opts.auto_grow_warmset || opts.learn_descendants) {
    baseline_loaded_mods = vm.jit().snapshotLoadedModuleIds();
  }
  uint64_t delta_seq = 0;
  bool shutdown_requested = false;
  bool cached_stale = false;
  std::unordered_map<std::string, jit::PreloadedFileStamp> rejected_stamps;
  Clock::time_point last_stale_check = Clock::time_point::min();
  Clock::time_point idle_since = Clock::now();

  auto checkStaleDebounced = [&]() -> bool {
    if (cached_stale) return true;
    auto now = Clock::now();
    if (last_stale_check == Clock::time_point::min() ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_stale_check).count() >=
            250) {
      last_stale_check = now;
      cached_stale = vm.isWarmsetStale();
    }
    return cached_stale;
  };

  auto prepareHotswapOnStale = [&]() -> uint8_t {
    if (cached_stale || vm.isManifestStale()) {
      cached_stale = true;
      return kStatusStale;
    }

    auto stale_files = vm.collectStalePreloadedFiles();
    if (stale_files.empty()) {
      rejected_stamps.clear();
      return kStatusOk;
    }

    for (const auto& s : stale_files) {
      if (s.missing || s.new_stamp.size < 0 || s.path.empty()) {
        if (opts.exit_on_stale) cached_stale = true;
        return kStatusStale;
      }
    }

    bool all_rejected = true;
    for (const auto& s : stale_files) {
      auto it = rejected_stamps.find(s.path);
      if (it == rejected_stamps.end() || !sameFileStamp(it->second, s.new_stamp)) {
        all_rejected = false;
        break;
      }
    }
    if (all_rejected) {
      return kStatusStale;
    }

    std::vector<hotswap::SwapModuleInput> inputs;
    std::unordered_set<std::string> seen_paths;
    inputs.reserve(stale_files.size());
    for (const auto& s : stale_files) {
      if (!seen_paths.insert(s.path).second) continue;
      hotswap::SwapModuleInput in;
      in.bitcode_path = s.path;
      in.sub_module_index = 0;
      in.pin_sub_module = false;  // Auto-expand split-LTO #0..#K-1 atomically.
      inputs.push_back(std::move(in));
    }

    hotswap::SwapOptions swap_opts;
    swap_opts.run_new_ctors = false;
    swap_opts.codegen_opt_level = 0;  // FastISel for minimal swap latency.
    swap_opts.parallel_compile = true;

    auto swap_res = vm.hotswap().swapModules(inputs, swap_opts);
    int tc = 0;
    if (!waitForSingleThreaded(1000, tc)) {
      std::cerr << "[llvmvm:zygote] error: refusing to fork with " << tc
                << " active threads after auto-hotswap\n";
      return kStatusForkError;
    }

    if (!swap_res.ok) {
      if (opts.vm_cfg.verbose) {
        std::cerr << "[llvmvm:zygote] auto-hotswap rejected (" << swap_res.error_message
                  << "); falling back to stale\n";
      }
      for (const auto& s : stale_files) {
        rejected_stamps[s.path] = s.new_stamp;
      }
      return kStatusStale;
    }

    if (!swap_res.deferred_new_ctors.empty()) {
      vm.appendDeferredSwapCtors(swap_res.deferred_new_ctors);
    }
    std::vector<jit::PreloadedFileStamp> updated_stamps;
    updated_stamps.reserve(stale_files.size());
    for (const auto& s : stale_files) {
      rejected_stamps.erase(s.path);
      updated_stamps.push_back(s.new_stamp);
    }
    vm.updatePreloadedFileStamps(updated_stamps);
    if (auto* ctrl = vm.controlServer()) {
      ctrl->updateProcessDescriptor();
    }
    if (opts.vm_cfg.verbose) {
      std::cerr << "[llvmvm:zygote] auto-hotswapped " << swap_res.swapped_modules.size()
                << " module(s), epoch=" << swap_res.new_epoch
                << " (" << swap_res.timings.total_ms << "ms)\n";
    }
    return kStatusOk;
  };

  auto absorbPendingWarmsetGrowth = [&]() {
    if (pending_growth_files.empty() && pending_descendants.empty()) return;
    std::vector<std::string> batch = std::move(pending_growth_files);
    pending_growth_files.clear();
    auto learned = vm.descendantWarmset(pending_descendants);
    pending_descendants.clear();
    if (batch.empty() && learned.module_canonical_ids.empty()) return;
    stale_watch.reset();  // Newly preloaded paths may be in unwatched directories.
    auto grow_res = [&]() -> Result<jit::WarmsetPreloadStats> {
      if (batch.empty()) return vm.preloadWarmsetData(learned);
      jit::WarmsetData combined;
      if (auto err = mergeWarmsetFiles(batch, combined); err) return err;
      combined.module_canonical_ids.insert(combined.module_canonical_ids.end(),
                                          learned.module_canonical_ids.begin(),
                                          learned.module_canonical_ids.end());
      return vm.preloadWarmsetData(combined);
    }();
    for (const auto& p : batch) {
      unlink(p.c_str());
    }
    if (grow_res.ok()) {
      const size_t previous_count = baseline_loaded_mods.size();
      baseline_loaded_mods = vm.jit().snapshotLoadedModuleIds();
      // Snapshot the resident union, not just this batch. Only the server writes it.
      if (!opts.save_warmset_path.empty() && baseline_loaded_mods.size() > previous_count) {
        if (auto err = vm.saveWarmsetFile(opts.save_warmset_path, /*min_bitcode_modules=*/1); err) {
          std::cerr << "[llvmvm:zygote] warning: failed to persist warmset: " << err.message << "\n";
        }
      }
      if (auto* ctrl = vm.controlServer()) {
        ctrl->updateProcessDescriptor();
      }
      if (opts.vm_cfg.verbose) {
        const auto& s = grow_res.value();
        std::cerr << "[llvmvm:zygote] auto-grew warmset (" << batch.size()
                  << " delta file(s)): learned=" << learned.module_canonical_ids.size()
                  << " materialized=" << s.materialized_modules
                  << " linked=" << s.linked_modules
                  << " upgraded_slots=" << s.upgraded_slots
                  << " elapsed=" << s.elapsed_ms << "ms\n";
      }
    } else if (opts.vm_cfg.verbose) {
      std::cerr << "[llvmvm:zygote] warning: auto-grow warmset failed: "
                << grow_res.error().message << "\n";
    }
    int tc = 0;
    (void)waitForSingleThreaded(1000, tc);
  };

  auto reapChildren = [&]() {
    int wstatus = 0;
    while (true) {
      pid_t pid = waitpid(-1, &wstatus, WNOHANG);
      if (pid <= 0) break;
      for (auto it = workers.begin(); it != workers.end(); ++it) {
        if (it->pid == pid) {
          if (it->tracker && WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0) {
            it->tracker->forEachLoaded([&](ModuleId id) {
              if (!baseline_loaded_mods.contains(id)) pending_descendants.insert(id);
            });
          }
          if (!it->delta_warmset_path.empty()) {
            std::error_code dec;
            if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0 &&
                std::filesystem::exists(it->delta_warmset_path, dec)) {
              pending_growth_files.push_back(std::move(it->delta_warmset_path));
            } else {
              unlink(it->delta_warmset_path.c_str());
            }
          }
          if (it->client_fd >= 0) {
            (void)sendResponse(it->client_fd, kStatusOk, static_cast<int32_t>(wstatus));
            close(it->client_fd);
          }
          workers.erase(it);
          break;
        }
      }
      if (workers.empty()) {
        idle_since = Clock::now();
      }
    }
  };

  while (!shutdown_requested) {
    if (cached_stale && opts.exit_on_stale && workers.empty()) {
      break;
    }

    std::vector<struct pollfd> pfds;
    pfds.reserve(3 + workers.size());
    pfds.push_back({sig_fd, POLLIN, 0});
    int listen_poll_idx = -1;
    if (listen_fd >= 0) {
      listen_poll_idx = static_cast<int>(pfds.size());
      pfds.push_back({listen_fd, POLLIN, 0});
    }
    int ctrl_poll_idx = -1;
    const int ctrl_fd = vm.passiveControlListenFd();
    if (ctrl_fd >= 0) {
      ctrl_poll_idx = static_cast<int>(pfds.size());
      pfds.push_back({ctrl_fd, POLLIN, 0});
    }
    const size_t base_worker_poll = pfds.size();
    std::vector<pid_t> poll_to_pid;
    poll_to_pid.reserve(workers.size());
    for (size_t i = 0; i < workers.size(); ++i) {
      if (workers[i].client_fd >= 0) {
        pfds.push_back({workers[i].client_fd, POLLIN, 0});
        poll_to_pid.push_back(workers[i].pid);
      }
    }

    auto now = Clock::now();
    int timeout_ms = -1;
    auto clampTimeout = [&](int ms) {
      if (ms < 0) ms = 0;
      if (timeout_ms < 0 || ms < timeout_ms) timeout_ms = ms;
    };

    for (const auto& w : workers) {
      if (w.kill_deadline.has_value()) {
        int rem = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(*w.kill_deadline - now).count());
        clampTimeout(rem);
      }
    }
    if (workers.empty() && opts.idle_timeout_sec > 0) {
      auto idle_deadline = idle_since + std::chrono::seconds(opts.idle_timeout_sec);
      int rem = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(idle_deadline - now).count());
      if (rem <= 0) break;
      clampTimeout(rem);
    }

    int pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), timeout_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }

    now = Clock::now();

    // 1. Handle signals (SIGCHLD, SIGTERM, SIGINT).
    if (pfds[0].revents & POLLIN) {
      struct signalfd_siginfo ssi {};
      while (read(sig_fd, &ssi, sizeof(ssi)) == static_cast<ssize_t>(sizeof(ssi))) {
        if (ssi.ssi_signo == SIGTERM || ssi.ssi_signo == SIGINT) {
          shutdown_requested = true;
        } else if (ssi.ssi_signo == SIGCHLD) {
          reapChildren();
        }
      }
    }
    if (shutdown_requested) break;

    // 2. Handle client disconnects (e.g. launcher timed out and SIGKILLed the thin stub).
    //    Look up by pid (not index) because reapChildren() above may have erased entries.
    for (size_t pi = 0; pi < poll_to_pid.size(); ++pi) {
      short rev = pfds[base_worker_poll + pi].revents;
      if (rev == 0) continue;
      const pid_t target_pid = poll_to_pid[pi];
      ActiveWorker* wp = nullptr;
      for (auto& w : workers) {
        if (w.pid == target_pid) {
          wp = &w;
          break;
        }
      }
      if (!wp || wp->client_fd < 0) continue;
      bool disconnected = (rev & (POLLHUP | POLLERR | POLLNVAL)) != 0;
      if (!disconnected && (rev & POLLIN)) {
        char peek_byte = 0;
        ssize_t pn = recv(wp->client_fd, &peek_byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (pn == 0 || (pn < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
          disconnected = true;
        }
      }
      if (disconnected) {
        close(wp->client_fd);
        wp->client_fd = -1;
        (void)kill(-wp->pid, SIGTERM);
        wp->kill_deadline = now + std::chrono::milliseconds(500);
      }
    }

    // 3. Escalate SIGTERM -> SIGKILL for disconnected workers past their 500 ms grace period.
    for (auto& w : workers) {
      if (w.kill_deadline.has_value() && now >= *w.kill_deadline) {
        (void)kill(-w.pid, SIGKILL);
        w.kill_deadline.reset();
      }
    }
    reapChildren();
    if (workers.empty()) {
      absorbPendingWarmsetGrowth();
    }

    // 3.5. Handle passive ControlServer JSON-RPC requests in-thread (zero background threads).
    if (ctrl_poll_idx >= 0 && (pfds[static_cast<size_t>(ctrl_poll_idx)].revents & POLLIN)) {
      const uint64_t swaps_before = vm.hotswap().totalSwapCount();
      const uint64_t reloads_before = vm.manifestReloadCount();
      const bool fence_before = vm.isDirtyFenceActive();
      vm.handlePassiveControlClient(1000);
      stale_watch.reset();
      if (vm.hotswap().totalSwapCount() != swaps_before ||
          vm.manifestReloadCount() != reloads_before) {
        cached_stale = false;
        rejected_stamps.clear();
      }
      if (fence_before && !vm.isDirtyFenceActive() && pending_checkpoint_after_ctors) {
        if (!runCheckpoint()) {
          shutdown_requested = true;
          break;
        }
        pending_checkpoint_after_ctors = false;
        stale_watch.reset();
      }
      if (opts.auto_grow_warmset || opts.learn_descendants) {
        baseline_loaded_mods = vm.jit().snapshotLoadedModuleIds();
      }
      int tc = 0;
      if (!waitForSingleThreaded(1000, tc)) {
        std::cerr << "[llvmvm:zygote] warning: " << tc
                  << " active threads after passive control RPC\n";
      }
    }

    // 4. Accept incoming worker spawn requests.
    if (listen_poll_idx >= 0 && (pfds[static_cast<size_t>(listen_poll_idx)].revents & POLLIN)) {
      while (true) {
        int cfd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
          if (errno == EINTR) continue;
          break;
        }
        cfd = moveFdAboveStdio(cfd);
        if (cfd < 0) continue;

        const auto accepted = Clock::now();
        ClientRequest req;
        RecvReqStatus rstat = recvClientRequest(cfd, req);
        if (rstat != RecvReqStatus::Ok) {
          close(cfd);
          continue;
        }

        // Fail closed while an --exclude-dirty build-overlap fence is still armed.
        if (vm.isDirtyFenceActive()) {
          if (opts.vm_cfg.verbose) {
            std::cerr << "[llvmvm:zygote] rejecting fork request while --exclude-dirty fence is active\n";
          }
          req.closeFds();
          (void)sendResponse(cfd, kStatusStale, 0);
          close(cfd);
          continue;
        }

        const auto received = Clock::now();
        vm.refreshDemandCompiler();
        bool reused_scan = false;
        if (opts.hotswap_on_stale) {
          reused_scan = stale_watch.canReuse(vm.jit(), !workers.empty()) && !vm.isManifestStale();
          const uint8_t prep = reused_scan ? kStatusOk : prepareHotswapOnStale();
          stale_watch.setClean(prep == kStatusOk);
          if (prep != kStatusOk) {
            req.closeFds();
            (void)sendResponse(cfd, prep, 0);
            close(cfd);
            continue;
          }
        } else if (checkStaleDebounced()) {
          req.closeFds();
          (void)sendResponse(cfd, kStatusStale, 0);
          close(cfd);
          continue;
        }

        const auto checked = Clock::now();
        absorbPendingWarmsetGrowth();

        // Re-verify single-threaded state right before fork() (transient parallelFor / swap
        // threads may still be finishing kernel exit from /proc/self/task).
        int pre_fork_threads = 0;
        if (!waitForSingleThreaded(1000, pre_fork_threads)) {
          std::cerr << "[llvmvm:zygote] error: refusing to fork with " << pre_fork_threads
                    << " active threads\n";
          req.closeFds();
          (void)sendResponse(cfd, kStatusForkError, 0);
          close(cfd);
          continue;
        }

        std::string worker_delta_path;
        std::unique_ptr<jit::DescendantModuleTracker> tracker;
        if (opts.learn_descendants) {
          tracker = std::make_unique<jit::DescendantModuleTracker>(vm.manifest().moduleCount());
          if (!tracker->valid()) {
            std::cerr << "[llvmvm:zygote] warning: descendant tracking unavailable for worker\n";
            tracker.reset();
          }
        } else if (opts.auto_grow_warmset) {
          worker_delta_path = "/tmp/llvmvm-delta-" +
                              std::to_string(static_cast<long>(getpid())) + "-" +
                              std::to_string(++delta_seq) + ".warmset";
        }

        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);

        const auto forking = Clock::now();
        pid_t child = fork();
        if (child < 0) {
          req.closeFds();
          (void)sendResponse(cfd, kStatusForkError, 0);
          close(cfd);
          continue;
        }

        if (child == 0) {
          // Forked test worker process.
          const auto forked = Clock::now();
          (void)setpgid(0, 0);
          std::signal(SIGPIPE, SIG_DFL);
          std::signal(SIGCHLD, SIG_DFL);
          std::signal(SIGTERM, SIG_DFL);
          std::signal(SIGINT, SIG_DFL);
          sigset_t empty_mask;
          sigemptyset(&empty_mask);
          (void)sigprocmask(SIG_SETMASK, &empty_mask, nullptr);

          // Close ALL server-internal FDs BEFORE installFdsInChild() so they never collide
          // with target descriptor numbers (3, 7, ...). Passive ControlServer's listen_fd_
          // was already closed inside pthread_atfork's afterForkChild().
          stale_watch.reset();
          if (listen_fd >= 0) close(listen_fd);
          close(sig_fd);
          close(cfd);
          for (auto& w : workers) {
            if (w.client_fd >= 0) close(w.client_fd);
            w.tracker.reset();  // Do not retain sibling trees' writable bitsets.
          }

          if (!installFdsInChild(req.fds)) {
            _exit(127);
          }
          if (!req.cwd.empty()) {
            (void)chdir(req.cwd.c_str());
          }
          applyChildEnvironment(req.envp, req.argv, opts.allow_subproc_roles, opts.socket_path,
                                control_socket);

          std::vector<char*> argv_ptrs;
          argv_ptrs.reserve(req.argv.size() + 1);
          for (auto& a : req.argv) argv_ptrs.push_back(a.data());
          argv_ptrs.push_back(nullptr);

          const ProcessRole child_role =
              detectProcessRole(req.argv, /*is_chrome_launcher=*/true);
          vm.resetForForkedChild(req.argv, child_role);

          vm.jit().setDescendantTracker(tracker.get());
          LLVMVM::MainTimings times;
          const auto before = profile ? vm.jit().stats() : jit::JITStats{};
          auto res = vm.runMain(static_cast<int>(req.argv.size()), argv_ptrs.data(),
                                profile ? &times : nullptr);
          if (!res.ok()) {
            std::cerr << "[llvmvm:zygote-child] fatal: " << res.error().message << "\n";
            std::cerr.flush();
            _exit(127);
          }
          const int rc = res.value();
          if (rc == 0) {
            if (!worker_delta_path.empty()) {
              (void)vm.saveWarmsetDeltaFile(worker_delta_path, baseline_loaded_mods,
                                            opts.auto_grow_min_modules);
            }
            if (const char* rec_dir = std::getenv("LLVMVM_RECORD_WARMSET_DIR");
                rec_dir && *rec_dir) {
              if (auto werr = vm.recordWarmsetToDir(rec_dir, child_role);
                  werr && opts.vm_cfg.verbose) {
                std::cerr << "[llvmvm:zygote-child] warning: recordWarmsetToDir failed: "
                          << werr.message << "\n";
              }
            }
          }
          vm.shutdown();
          if (profile) {
            const auto after = vm.jit().stats();
            auto ms = [](Clock::duration d) {
              return std::chrono::duration<double, std::milli>(d).count();
            };
            auto delta = [](uint64_t a, uint64_t b) {
              return static_cast<unsigned long long>(a - b);
            };
            const auto& hits = after.cache_hits_by_tier;
            const auto& base_hits = before.cache_hits_by_tier;
            const auto& compiled = after.compiled_by_tier;
            const auto& base_compiled = before.compiled_by_tier;
            std::fprintf(stderr,
                         "[llvmvm:worker pid=%d ppid=%d role=%s] accept=%.3fms stale=%.3fms "
                         "reused_scan=%d fork=%.3fms ctor_load=%.3fms ctor_run=%.3fms "
                         "guest=%.3fms bc=%llu nat=%llu hit=%llu miss=%llu "
                         "hit(post/o1/o0/other)=%llu/%llu/%llu/%llu "
                         "compiled(post/o1/o0/other)=%llu/%llu/%llu/%llu\n",
                         static_cast<int>(getpid()), static_cast<int>(getppid()),
                         processRoleToString(child_role).data(), ms(received - accepted),
                         ms(checked - received), reused_scan, ms(forked - forking),
                         times.ctor_load_ms, times.ctor_run_ms, times.guest_ms,
                         delta(after.bitcode_modules_loaded, before.bitcode_modules_loaded),
                         delta(after.native_elf_modules_loaded, before.native_elf_modules_loaded),
                         delta(after.cache_hits, before.cache_hits),
                         delta(after.cache_misses, before.cache_misses),
                         delta(hits.post_link, base_hits.post_link), delta(hits.o1, base_hits.o1),
                         delta(hits.o0, base_hits.o0), delta(hits.other, base_hits.other),
                         delta(compiled.post_link, base_compiled.post_link),
                         delta(compiled.o1, base_compiled.o1), delta(compiled.o0, base_compiled.o0),
                         delta(compiled.other, base_compiled.other));
            vm.jit().dumpProfile("worker");
          }
          std::cout.flush();
          std::cerr.flush();
          std::fflush(nullptr);
          _exit(rc);
        }

        // Parent zygote: establish process group, release parent copies of child FDs,
        // and send 1-byte kStatusStarted ack so the thin client closes its borrowed FDs >= 3
        // immediately (preserving exact pipe EOF semantics while the worker runs).
        (void)setpgid(child, child);
        req.closeFds();
        const uint8_t started_byte = kStatusStarted;
        if (!writeAll(cfd, &started_byte, 1)) {
          close(cfd);
          (void)kill(-child, SIGTERM);
          workers.push_back(ActiveWorker{child, -1, Clock::now() + std::chrono::milliseconds(500),
                                         std::move(worker_delta_path), std::move(tracker)});
        } else {
          workers.push_back(ActiveWorker{child, cfd, std::nullopt, std::move(worker_delta_path),
                                         std::move(tracker)});
        }
      }
    }

    if (workers.empty() && opts.idle_timeout_sec > 0) {
      if (Clock::now() >= idle_since + std::chrono::seconds(opts.idle_timeout_sec)) {
        break;
      }
    }
  }

  // Graceful shutdown: stop listening, unlink socket, and terminate any active worker subtrees.
  if (listen_fd >= 0) {
    close(listen_fd);
    listen_fd = -1;
  }
  unlink(opts.socket_path.c_str());

  if (!workers.empty()) {
    for (auto& w : workers) {
      if (w.client_fd >= 0) {
        close(w.client_fd);
        w.client_fd = -1;
      }
      (void)kill(-w.pid, SIGTERM);
    }
    const auto grace_end = Clock::now() + std::chrono::milliseconds(500);
    while (!workers.empty() && Clock::now() < grace_end) {
      reapChildren();
      if (!workers.empty()) usleep(20000);
    }
    for (auto& w : workers) {
      (void)kill(-w.pid, SIGKILL);
    }
    for (auto& w : workers) {
      int st = 0;
      while (waitpid(w.pid, &st, 0) < 0 && errno == EINTR) {}
      if (!w.delta_warmset_path.empty()) {
        unlink(w.delta_warmset_path.c_str());
      }
    }
    workers.clear();
  }
  for (const auto& p : pending_growth_files) {
    unlink(p.c_str());
  }
  pending_growth_files.clear();

  vm.stopPassiveControlServer();
  close(sig_fd);
  return 0;
}

TestZygoteClientResult runTestZygoteClient(const std::string& socket_path,
                                           int argc,
                                           char** argv) {
  TestZygoteClientResult out;
  if (socket_path.empty() || argc <= 0) return out;

  struct sockaddr_un addr {};
  if (socket_path.size() >= sizeof(addr.sun_path)) return out;

  // Save prior signal dispositions so fallback to normal execution sees untouched handlers.
  struct sigaction old_term {}, old_int {}, old_pipe {};
  struct sigaction sa_term {};
  sa_term.sa_handler = clientTermHandler;
  sigemptyset(&sa_term.sa_mask);
  sa_term.sa_flags = 0;
  struct sigaction sa_ign {};
  sa_ign.sa_handler = SIG_IGN;
  sigemptyset(&sa_ign.sa_mask);

  (void)sigaction(SIGTERM, &sa_term, &old_term);
  (void)sigaction(SIGINT, &sa_term, &old_int);
  (void)sigaction(SIGPIPE, &sa_ign, &old_pipe);

  auto restoreSignals = [&]() {
    (void)sigaction(SIGTERM, &old_term, nullptr);
    (void)sigaction(SIGINT, &old_int, nullptr);
    (void)sigaction(SIGPIPE, &old_pipe, nullptr);
  };

  // Record which stdio FDs (0/1/2) are closed BEFORE opening any internal FDs, and keep
  // both the control socket and /dev/null substitutes >= 3 so closed stdio slots are never
  // hijacked by the Unix socket.
  bool std_closed[3] = {false, false, false};
  for (int i = 0; i < 3; ++i) {
    std_closed[i] = (fcntl(i, F_GETFD) < 0);
  }

  int sock = moveFdAboveStdio(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  if (sock < 0) {
    restoreSignals();
    return out;
  }

  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);
  if (connect(sock, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    close(sock);
    restoreSignals();
    return out;
  }

  // Collect all exec-visible (non-CLOEXEC) FDs, substituting owned /dev/null FDs for any
  // closed stdio slots (0/1/2) while keeping live inherited FDs borrowed for safe fallback.
  std::vector<InheritedFd> inherited_fds;
  if (!collectInheritedFds(sock, std_closed, inherited_fds) ||
      inherited_fds.size() > kMaxZygoteFds) {
    closeInheritedFds(inherited_fds);
    close(sock);
    restoreSignals();
    return out;
  }

  // Serialize request payload: cwd, argc, argv[], envc, envp[], target_fd_nums[].
  std::string cwd;
  {
    std::error_code ec;
    auto cp = std::filesystem::current_path(ec);
    if (!ec) cwd = cp.string();
  }
  std::vector<std::string_view> env_list;
  if (environ) {
    for (char** ep = environ; *ep != nullptr; ++ep) {
      env_list.emplace_back(*ep);
    }
  }

  std::vector<uint8_t> payload;
  payload.reserve(4096);
  appendStr(payload, cwd);
  appendU32(payload, static_cast<uint32_t>(argc));
  for (int i = 0; i < argc; ++i) {
    appendStr(payload, argv[i] ? std::string_view(argv[i]) : std::string_view());
  }
  appendU32(payload, static_cast<uint32_t>(env_list.size()));
  for (std::string_view ev : env_list) {
    appendStr(payload, ev);
  }
  for (const auto& entry : inherited_fds) {
    appendU32(payload, static_cast<uint32_t>(entry.target_fd));
  }

  if (payload.size() > kMaxPayloadBytes) {
    closeInheritedFds(inherited_fds);
    close(sock);
    restoreSignals();
    return out;
  }

  ZygoteHeader hdr;
  hdr.payload_len = static_cast<uint32_t>(payload.size());
  hdr.fd_count = static_cast<uint32_t>(inherited_fds.size());

  const auto send_deadline = Clock::now() + std::chrono::seconds(5);
  if (!writeAll(sock, &hdr, sizeof(hdr)) ||
      !sendFdsChunked(sock, inherited_fds, send_deadline) ||
      !writeAll(sock, payload.data(), payload.size())) {
    closeInheritedFds(inherited_fds);
    close(sock);
    restoreSignals();
    return out;
  }

  // Wait for 1-byte kStatusStarted ack (delegation committed) or rejection (kStatusStale /
  // kStatusForkError -> fall back locally with all borrowed FDs still intact).
  uint8_t first_status = 0;
  if (!readExactBlocking(sock, &first_status, 1)) {
    closeInheritedFds(inherited_fds);
    close(sock);
    restoreSignals();
    return out;
  }
  if (first_status != kStatusStarted) {
    uint8_t discard[4] = {};
    (void)readExactBlocking(sock, discard, sizeof(discard));
    closeInheritedFds(inherited_fds);
    close(sock);
    restoreSignals();
    return out;
  }

  // Delegation is committed: immediately close all borrowed FDs >= 3 (plus owned /dev/null
  // substitutes) so pipes observe exact EOF when the remote worker closes its ends.
  for (const auto& entry : inherited_fds) {
    if (!entry.owned && entry.src_fd >= 3) {
      close(entry.src_fd);
    }
  }
  closeInheritedFds(inherited_fds);

  // Block until worker exits on the zygote server and returns {status, wstatus}.
  uint8_t resp[5] = {};
  if (!readExactBlocking(sock, resp, sizeof(resp))) {
    close(sock);
    restoreSignals();
    out.delegated = true;
    out.signaled = false;
    out.exit_code = 1;
    return out;
  }
  close(sock);
  restoreSignals();

  const uint8_t status = resp[0];
  int32_t wstatus = 0;
  std::memcpy(&wstatus, resp + 1, sizeof(wstatus));
  if (status != kStatusOk) {
    out.delegated = true;
    out.signaled = false;
    out.exit_code = 1;
    return out;
  }

  out.delegated = true;
  if (WIFEXITED(wstatus)) {
    out.signaled = false;
    out.exit_code = WEXITSTATUS(wstatus);
  } else if (WIFSIGNALED(wstatus)) {
    out.signaled = true;
    out.signal_num = WTERMSIG(wstatus);
    out.exit_code = 128 + out.signal_num;
  } else {
    out.signaled = false;
    out.exit_code = 1;
  }
  return out;
}

bool waitForTestZygoteReady(pid_t zygote_pid,
                            const std::string& socket_path,
                            int timeout_ms) {
  struct sockaddr_un addr {};
  if (socket_path.size() >= sizeof(addr.sun_path)) return false;
  addr.sun_family = AF_UNIX;
  std::memcpy(addr.sun_path, socket_path.c_str(), socket_path.size() + 1);

  const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  while (Clock::now() < deadline) {
    if (zygote_pid > 0) {
      int st = 0;
      pid_t r = waitpid(zygote_pid, &st, WNOHANG);
      if (r == zygote_pid) {
        return false;  // Zygote exited prematurely.
      }
    }
    int fd = moveFdAboveStdio(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (fd >= 0) {
      if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0) {
        close(fd);
        return true;
      }
      close(fd);
    }
    usleep(25000);
  }
  return false;
}

}  // namespace llvmvm
