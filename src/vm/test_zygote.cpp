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
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "llvmvm/vm/vm.h"

extern char** environ;

namespace llvmvm {

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kMaxPayloadBytes = 16U * 1024U * 1024U;
constexpr uint8_t kStatusOk = 0;
constexpr uint8_t kStatusStale = 1;
constexpr uint8_t kStatusForkError = 2;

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
  int fds[3] = {-1, -1, -1};

  void closeFds() {
    for (int& fd : fds) {
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
    }
  }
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

  uint8_t hdr[4] = {};
  struct iovec iov {hdr, sizeof(hdr)};
  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 3)] = {};
  struct msghdr msg {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);

  ssize_t n = 0;
  while (true) {
    n = recvmsg(cfd, &msg, MSG_CMSG_CLOEXEC);
    if (n < 0 && errno == EINTR) continue;
    break;
  }
  if (n == 0) {
    // Readiness probe (connect + immediate close).
    return RecvReqStatus::ProbeEof;
  }
  if (n < 0) return RecvReqStatus::Error;

  // Extract SCM_RIGHTS FDs (close any extras if malformed).
  std::vector<int> got_fds;
  for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm != nullptr; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
      size_t payload_bytes = cm->cmsg_len - CMSG_LEN(0);
      size_t count = payload_bytes / sizeof(int);
      const auto* fdp = reinterpret_cast<const int*>(CMSG_DATA(cm));
      for (size_t i = 0; i < count; ++i) {
        got_fds.push_back(fdp[i]);
      }
    }
  }
  auto closeGot = [&]() {
    for (int f : got_fds) {
      if (f >= 0) close(f);
    }
    got_fds.clear();
  };

  if ((msg.msg_flags & MSG_CTRUNC) || got_fds.size() != 3) {
    closeGot();
    return RecvReqStatus::Error;
  }
  for (int i = 0; i < 3; ++i) req.fds[i] = got_fds[i];

  if (static_cast<size_t>(n) < sizeof(hdr)) {
    if (!readExactTimeout(cfd, hdr + n, sizeof(hdr) - static_cast<size_t>(n), deadline)) {
      req.closeFds();
      return RecvReqStatus::Error;
    }
  }

  uint32_t payload_len = 0;
  std::memcpy(&payload_len, hdr, 4);
  if (payload_len == 0 || payload_len > kMaxPayloadBytes) {
    req.closeFds();
    return RecvReqStatus::Error;
  }

  std::vector<uint8_t> payload(payload_len);
  if (!readExactTimeout(cfd, payload.data(), payload_len, deadline)) {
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
  if (off != payload.size()) {
    req.closeFds();
    return RecvReqStatus::Error;
  }
  return RecvReqStatus::Ok;
}

// Safely installs received FDs onto 0, 1, 2 without clobbering any overlapping FD numbers.
void installStdFdsInChild(int fds[3]) {
  for (int i = 0; i < 3; ++i) {
    if (fds[i] >= 0 && fds[i] < 3) {
      int moved = fcntl(fds[i], F_DUPFD_CLOEXEC, 3);
      if (moved >= 0) {
        close(fds[i]);
        fds[i] = moved;
      }
    }
  }
  for (int i = 0; i < 3; ++i) {
    if (fds[i] >= 0) {
      while (dup2(fds[i], i) < 0 && errno == EINTR) {}
    }
  }
  for (int i = 0; i < 3; ++i) {
    if (fds[i] >= 3) {
      close(fds[i]);
      fds[i] = -1;
    }
  }
}

void applyChildEnvironment(const std::vector<std::string>& envp) {
  clearenv();
  for (const auto& kv : envp) {
    size_t eq = kv.find('=');
    if (eq == std::string::npos || eq == 0) continue;
    std::string key = kv.substr(0, eq);
    if (key == "LLVMVM_TEST_ZYGOTE_SOCK") continue;
    setenv(key.c_str(), kv.c_str() + eq + 1, 1);
  }
  unsetenv("LLVMVM_TEST_ZYGOTE_SOCK");
}

struct ActiveWorker {
  pid_t pid = -1;
  int client_fd = -1;
  std::optional<Clock::time_point> kill_deadline;
};

}  // namespace

int runTestZygoteServer(const TestZygoteServerOptions& opts) {
  if (opts.socket_path.empty()) {
    std::cerr << "[llvmvm:zygote] error: --socket is required\n";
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

  LLVMVM vm(std::move(vm_cfg));
  if (auto err = vm.initialize(); err) {
    std::cerr << "[llvmvm:zygote] VM initialize failed: " << err.message << "\n";
    return 2;
  }

  std::error_code ec;
  if (!opts.warmset_path.empty() && std::filesystem::exists(opts.warmset_path, ec)) {
    auto ws_res = vm.preloadWarmsetFile(opts.warmset_path);
    if (!ws_res.ok()) {
      std::cerr << "[llvmvm:zygote] warning: warmset preload failed ("
                << ws_res.error().message << "); serving unpreloaded zygote\n";
    } else if (opts.vm_cfg.verbose) {
      const auto& s = ws_res.value();
      std::cerr << "[llvmvm:zygote] preloaded warmset: requested=" << s.requested_modules
                << " matched=" << s.matched_modules
                << " materialized=" << s.materialized_modules
                << " linked=" << s.linked_modules
                << " upgraded_slots=" << s.upgraded_slots
                << " skipped_errors=" << s.skipped_errors
                << " elapsed=" << s.elapsed_ms << "ms\n";
    }
  }

  // Guarantee single-threaded state before listen()/fork() so child processes never deadlock.
  int thread_count = 0;
  if (!waitForSingleThreaded(1000, thread_count)) {
    std::cerr << "[llvmvm:zygote] error: refusing to fork with " << thread_count
              << " active threads (must be 1)\n";
    return 2;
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
    close(sig_fd);
    return 0;
  }

  int listen_fd = moveFdAboveStdio(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  if (listen_fd < 0) {
    std::cerr << "[llvmvm:zygote] error: socket failed: " << std::strerror(errno) << "\n";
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
    close(listen_fd);
    close(sig_fd);
    return 2;
  }
  (void)chmod(opts.socket_path.c_str(), 0600);
  if (listen(listen_fd, 256) != 0) {
    std::cerr << "[llvmvm:zygote] error: listen failed: " << std::strerror(errno) << "\n";
    unlink(opts.socket_path.c_str());
    close(listen_fd);
    close(sig_fd);
    return 2;
  }

  std::vector<ActiveWorker> workers;
  bool shutdown_requested = false;
  bool cached_stale = false;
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

  auto reapChildren = [&]() {
    int wstatus = 0;
    while (true) {
      pid_t pid = waitpid(-1, &wstatus, WNOHANG);
      if (pid <= 0) break;
      for (auto it = workers.begin(); it != workers.end(); ++it) {
        if (it->pid == pid) {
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
    pfds.reserve(2 + workers.size());
    pfds.push_back({sig_fd, POLLIN, 0});
    int listen_poll_idx = -1;
    if (listen_fd >= 0) {
      listen_poll_idx = static_cast<int>(pfds.size());
      pfds.push_back({listen_fd, POLLIN, 0});
    }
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
    const size_t base_worker_poll = static_cast<size_t>(listen_poll_idx >= 0 ? 2 : 1);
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

        ClientRequest req;
        RecvReqStatus rstat = recvClientRequest(cfd, req);
        if (rstat != RecvReqStatus::Ok) {
          close(cfd);
          continue;
        }

        if (checkStaleDebounced()) {
          req.closeFds();
          (void)sendResponse(cfd, kStatusStale, 0);
          close(cfd);
          continue;
        }

        std::cout.flush();
        std::cerr.flush();
        std::fflush(nullptr);

        pid_t child = fork();
        if (child < 0) {
          req.closeFds();
          (void)sendResponse(cfd, kStatusForkError, 0);
          close(cfd);
          continue;
        }

        if (child == 0) {
          // Forked test worker process.
          (void)setpgid(0, 0);
          std::signal(SIGPIPE, SIG_DFL);
          std::signal(SIGCHLD, SIG_DFL);
          std::signal(SIGTERM, SIG_DFL);
          std::signal(SIGINT, SIG_DFL);
          sigset_t empty_mask;
          sigemptyset(&empty_mask);
          (void)sigprocmask(SIG_SETMASK, &empty_mask, nullptr);

          if (listen_fd >= 0) close(listen_fd);
          close(sig_fd);
          close(cfd);
          for (const auto& w : workers) {
            if (w.client_fd >= 0) close(w.client_fd);
          }

          installStdFdsInChild(req.fds);
          if (!req.cwd.empty()) {
            (void)chdir(req.cwd.c_str());
          }
          applyChildEnvironment(req.envp);

          std::vector<char*> argv_ptrs;
          argv_ptrs.reserve(req.argv.size() + 1);
          for (auto& a : req.argv) argv_ptrs.push_back(a.data());
          argv_ptrs.push_back(nullptr);

          const ProcessRole child_role =
              detectProcessRole(req.argv, /*is_chrome_launcher=*/true);
          vm.resetForForkedChild(req.argv, child_role);

          auto res = vm.runMain(static_cast<int>(req.argv.size()), argv_ptrs.data());
          if (!res.ok()) {
            std::cerr << "[llvmvm:zygote-child] fatal: " << res.error().message << "\n";
            std::cerr.flush();
            _exit(127);
          }
          const int rc = res.value();
          vm.shutdown();
          std::cout.flush();
          std::cerr.flush();
          std::fflush(nullptr);
          _exit(rc);
        }

        // Parent zygote: establish process group immediately and close child's stdio copies.
        (void)setpgid(child, child);
        req.closeFds();
        workers.push_back(ActiveWorker{child, cfd, std::nullopt});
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
    }
    workers.clear();
  }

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

  // Gather stdio FDs (substituting /dev/null for any of 0/1/2 that were closed on entry).
  int send_fds[3] = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO};
  int temp_null_fds[3] = {-1, -1, -1};
  auto closeTempNulls = [&]() {
    for (int& f : temp_null_fds) {
      if (f >= 0) {
        close(f);
        f = -1;
      }
    }
  };
  for (int i = 0; i < 3; ++i) {
    if (std_closed[i]) {
      int nfd = moveFdAboveStdio(open("/dev/null", O_RDWR | O_CLOEXEC));
      if (nfd < 0) {
        closeTempNulls();
        close(sock);
        restoreSignals();
        return out;
      }
      send_fds[i] = nfd;
      temp_null_fds[i] = nfd;
    }
  }

  // Serialize request payload: cwd, argc, argv[], envc, envp[].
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

  if (payload.size() > kMaxPayloadBytes) {
    closeTempNulls();
    close(sock);
    restoreSignals();
    return out;
  }

  // Send 4-byte payload_len + 3 stdio FDs via SCM_RIGHTS, then stream the payload.
  uint8_t hdr[4];
  uint32_t plen = static_cast<uint32_t>(payload.size());
  std::memcpy(hdr, &plen, 4);
  struct iovec iov {hdr, sizeof(hdr)};
  alignas(struct cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 3)] = {};
  struct msghdr msg {};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);
  struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int) * 3);
  std::memcpy(CMSG_DATA(cm), send_fds, sizeof(send_fds));

  ssize_t sn = 0;
  while (true) {
    sn = sendmsg(sock, &msg, MSG_NOSIGNAL);
    if (sn < 0 && errno == EINTR) continue;
    break;
  }
  closeTempNulls();

  if (sn <= 0) {
    close(sock);
    restoreSignals();
    return out;
  }
  if (static_cast<size_t>(sn) < sizeof(hdr)) {
    if (!writeAll(sock, hdr + sn, sizeof(hdr) - static_cast<size_t>(sn))) {
      close(sock);
      restoreSignals();
      return out;
    }
  }
  if (!writeAll(sock, payload.data(), payload.size())) {
    close(sock);
    restoreSignals();
    return out;
  }

  // Block until worker exits on the zygote server and returns {status, wstatus}.
  uint8_t resp[5] = {};
  if (!readExactBlocking(sock, resp, sizeof(resp))) {
    close(sock);
    restoreSignals();
    return out;
  }
  close(sock);
  restoreSignals();

  const uint8_t status = resp[0];
  int32_t wstatus = 0;
  std::memcpy(&wstatus, resp + 1, sizeof(wstatus));
  if (status != kStatusOk) {
    // Stale warmset or fork error -> caller falls through to normal local execution.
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
