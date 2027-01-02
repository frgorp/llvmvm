#include "llvmvm/hotswap/control_server.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "llvmvm/hotswap/json_util.h"

namespace llvmvm::hotswap {

namespace {

uint64_t nowEpochSeconds() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

uint64_t nowEpochMillis() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

ProcessRole parseProcessRole(std::string_view s) {
  if (s == "browser") return ProcessRole::Browser;
  if (s == "renderer") return ProcessRole::Renderer;
  if (s == "gpu" || s == "gpu-process") return ProcessRole::Gpu;
  if (s == "utility") return ProcessRole::Utility;
  if (s == "zygote") return ProcessRole::Zygote;
  return ProcessRole::Standalone;
}

bool sendAll(int fd, std::string_view data, int timeout_ms) {
  size_t sent = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (sent < data.size()) {
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - std::chrono::steady_clock::now())
                         .count();
    if (remaining <= 0) return false;
    struct pollfd pfd {fd, POLLOUT, 0};
    int pr = poll(&pfd, 1, static_cast<int>(remaining));
    if (pr < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (pr == 0) return false;
    ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool readLineWithTimeout(int fd, std::string& out, int timeout_ms, size_t max_bytes = 64ULL << 20) {
  out.clear();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  char buf[16384];
  while (out.size() < max_bytes) {
    auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                         deadline - std::chrono::steady_clock::now())
                         .count();
    if (remaining <= 0) return false;
    struct pollfd pfd {fd, POLLIN, 0};
    int pr = poll(&pfd, 1, static_cast<int>(remaining));
    if (pr < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (pr == 0) return false;
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) {
      return !out.empty();
    }
    const size_t un = static_cast<size_t>(n);
    if (const void* nl = std::memchr(buf, '\n', un)) {
      const size_t chunk_len = static_cast<size_t>(static_cast<const char*>(nl) - buf);
      out.append(buf, chunk_len);
      if (!out.empty() && out.back() == '\r') out.pop_back();
      return true;
    }
    out.append(buf, un);
  }
  return false;
}

const char* diffSeverityToStr(CompatibilityDiff::Severity s) {
  switch (s) {
    case CompatibilityDiff::Severity::Info: return "info";
    case CompatibilityDiff::Severity::Warning: return "warning";
    case CompatibilityDiff::Severity::Breaking: return "breaking";
  }
  return "breaking";
}

json::Value swapResultToJson(const SwapResult& res) {
  json::Value obj = json::Value::object();
  obj["ok"] = res.ok;
  obj["new_epoch"] = res.new_epoch;
  obj["error_message"] = res.error_message;

  json::Value mods = json::Value::array();
  for (const auto& m : res.swapped_modules) mods.asArrayMut().emplace_back(m);
  obj["swapped_modules"] = std::move(mods);

  json::Value syms = json::Value::array();
  for (const auto& s : res.swapped_symbols) syms.asArrayMut().emplace_back(s);
  obj["swapped_symbols"] = std::move(syms);

  json::Value diags = json::Value::array();
  for (const auto& d : res.diagnostics) {
    json::Value dj = json::Value::object();
    dj["severity"] = diffSeverityToStr(d.severity);
    dj["category"] = d.category;
    dj["name"] = d.name;
    dj["detail"] = d.detail;
    diags.asArrayMut().push_back(std::move(dj));
  }
  obj["diagnostics"] = std::move(diags);

  auto round2 = [](double v) { return std::round(v * 100.0) / 100.0; };
  json::Value tm = json::Value::object();
  tm["inspect_ms"] = round2(res.timings.inspect_ms);
  tm["validate_ms"] = round2(res.timings.validate_ms);
  tm["compile_ms"] = round2(res.timings.compile_ms);
  tm["commit_ms"] = round2(res.timings.commit_ms);
  tm["total_ms"] = round2(res.timings.total_ms);
  if (res.timings.load_ms > 0.0 || res.timings.codegen_ms > 0.0 ||
      res.timings.jitlink_ms > 0.0 || res.timings.meta_ms > 0.0) {
    tm["load_ms"] = round2(res.timings.load_ms);
    tm["meta_ms"] = round2(res.timings.meta_ms);
    tm["passes_ms"] = round2(res.timings.passes_ms);
    tm["codegen_ms"] = round2(res.timings.codegen_ms);
    tm["jitlink_ms"] = round2(res.timings.jitlink_ms);
    tm["lookup_ms"] = round2(res.timings.lookup_ms);
  }
  obj["timings_ms"] = std::move(tm);
  return obj;
}

std::string makeJsonRpcResult(const json::Value& id, const json::Value& result_val) {
  json::Value resp = json::Value::object();
  resp["jsonrpc"] = "2.0";
  resp["id"] = id;
  resp["result"] = result_val;
  return json::dump(resp);
}

std::string makeJsonRpcError(const json::Value& id, int code, std::string_view message) {
  json::Value resp = json::Value::object();
  resp["jsonrpc"] = "2.0";
  resp["id"] = id;
  json::Value err = json::Value::object();
  err["code"] = code;
  err["message"] = std::string(message);
  resp["error"] = std::move(err);
  return json::dump(resp);
}

std::vector<std::string> readProcCmdlineArgv() {
  std::vector<std::string> args;
  std::ifstream f("/proc/self/cmdline", std::ios::binary);
  if (!f) return args;
  std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  size_t start = 0;
  for (size_t i = 0; i < raw.size(); ++i) {
    // Split on both NUL and ASCII whitespace so Chromium's SetProcessTitleFromCommandLine()
    // (which rewrites argv with spaces in forked Zygote children!) is parsed accurately.
    if (raw[i] == '\0' || raw[i] == ' ' || raw[i] == '\t') {
      if (i > start) args.push_back(raw.substr(start, i - start));
      start = i + 1;
    }
  }
  if (start < raw.size()) args.push_back(raw.substr(start));
  return args;
}

bool isPidAlive(int32_t pid) {
  if (pid <= 0) return false;
  if (kill(static_cast<pid_t>(pid), 0) == 0) return true;
  return errno == EPERM;
}

}  // namespace

// ===========================================================================
// ControlServer
// ===========================================================================

ControlServer::ControlServer(const VMConfig& cfg,
                             MetadataStore* metadata,
                             HotswapManager* hotswap)
    : cfg_(cfg), metadata_(metadata), hotswap_(hotswap) {}

ControlServer::~ControlServer() { stop(); }

ProcessRole ControlServer::detectCurrentRole() const {
  if (passive_) {
    return ProcessRole::Zygote;
  }
  // Check LIVE /proc/self/cmdline FIRST (handles Chromium Zygote children that rewrite
  // argv via SetProcessTitleFromCommandLine after fork()!).
  auto self_argv = readProcCmdlineArgv();

  bool looks_like_chrome = false;
  auto scanChromeHint = [&](const std::vector<std::string>& vec) {
    for (const auto& a : vec) {
      if (a.find("chrome") != std::string::npos || a.find("headless_shell") != std::string::npos ||
          a.find("content_shell") != std::string::npos) {
        looks_like_chrome = true;
        break;
      }
    }
  };
  scanChromeHint(self_argv);
  if (!looks_like_chrome) scanChromeHint(cfg_.guest_argv);
  if (cfg_.manifest_path.find("chrome") != std::string::npos ||
      cfg_.manifest_path.find("headless") != std::string::npos) {
    looks_like_chrome = true;
  }

  ProcessRole live_role = detectProcessRole(self_argv, looks_like_chrome);
  if (live_role == ProcessRole::Renderer || live_role == ProcessRole::Gpu ||
      live_role == ProcessRole::Utility || live_role == ProcessRole::Zygote) {
    return live_role;
  }

  ProcessRole cfg_argv_role = detectProcessRole(cfg_.guest_argv, looks_like_chrome);
  if (cfg_argv_role != ProcessRole::Standalone && cfg_argv_role != ProcessRole::Browser) {
    return cfg_argv_role;
  }
  if (cfg_.role != ProcessRole::Standalone) {
    return cfg_.role;
  }
  return live_role;
}

std::string ControlServer::readSelfCmdline() const {
  auto args = readProcCmdlineArgv();
  if (args.empty()) args = cfg_.guest_argv;
  std::ostringstream oss;
  for (size_t i = 0; i < args.size(); ++i) {
    if (i > 0) oss << ' ';
    oss << args[i];
  }
  return oss.str();
}

Error ControlServer::start() {
  std::lock_guard<std::mutex> lock(srv_mu_);
  if (running_.load(std::memory_order_acquire)) {
    return Error::success();
  }

  const int32_t pid = static_cast<int32_t>(getpid());
  owner_pid_ = pid;
  started_at_sec_ = nowEpochSeconds();

  const std::string base_dir =
      cfg_.control_dir.empty() ? defaultControlBaseDir() : cfg_.control_dir;

  if (!cfg_.session_id.empty()) {
    session_id_ = cfg_.session_id;
  } else if (const char* env_sess = std::getenv("LLVMVM_SESSION"); env_sess && *env_sess) {
    session_id_ = env_sess;
  } else {
    session_id_ = "session-" + std::to_string(pid) + "-" + std::to_string(nowEpochMillis());
  }
  // Propagate session ID to all child processes spawned via fork/exec (Chrome multi-process!).
  setenv("LLVMVM_SESSION", session_id_.c_str(), 0);

  // CRITICAL for Chromium Linux Zygote (`content/zygote/zygote_main_linux.cc:146`):
  // The Zygote process asserts `sandbox::ThreadHelpers::IsSingleThreaded()` before
  // entering the zygote loop and forking renderers/utilities. Defer spawning the
  // ControlServer thread in the Zygote parent; `afterForkChild()` will start it in
  // every forked renderer/utility child!
  if (!after_zygote_fork_ && detectCurrentRole() == ProcessRole::Zygote) {
    deferred_for_zygote_ = true;
    return Error::success();
  }
  deferred_for_zygote_ = false;

  session_dir_ = base_dir + "/" + session_id_;
  std::error_code ec;
  std::filesystem::create_directories(session_dir_, ec);
  if (ec) {
    return Error::make(ErrorCode::IOError,
                       "failed to create control session dir '" + session_dir_ +
                           "': " + ec.message());
  }
  chmod(session_dir_.c_str(), 0700);

  socket_path_ = session_dir_ + "/proc-" + std::to_string(pid) + ".sock";
  desc_path_ = session_dir_ + "/proc-" + std::to_string(pid) + ".json";

  if (socket_path_.size() >= sizeof(sockaddr_un::sun_path)) {
    return Error::make(ErrorCode::InvalidArgument,
                       "control socket path exceeds sun_path limit: " + socket_path_);
  }

  unlink(socket_path_.c_str());

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("ControlServer socket() failed: ") + std::strerror(errno));
  }

  struct sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

  if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    close(fd);
    return Error::make(ErrorCode::IOError,
                       "ControlServer bind(" + socket_path_ + ") failed: " + std::strerror(err));
  }
  chmod(socket_path_.c_str(), 0600);

  if (listen(fd, 32) != 0) {
    int err = errno;
    close(fd);
    unlink(socket_path_.c_str());
    return Error::make(ErrorCode::IOError,
                       std::string("ControlServer listen() failed: ") + std::strerror(err));
  }

  if (pipe2(wake_pipe_, O_CLOEXEC | O_NONBLOCK) != 0) {
    int err = errno;
    close(fd);
    unlink(socket_path_.c_str());
    return Error::make(ErrorCode::IOError,
                       std::string("ControlServer pipe2() failed: ") + std::strerror(err));
  }

  listen_fd_ = fd;
  setenv("LLVMVM_CONTROL_SOCK", socket_path_.c_str(), 0);
  writeDescriptorFile();

  running_.store(true, std::memory_order_release);
  server_thread_ = std::make_unique<std::thread>(&ControlServer::acceptLoop, this);
  return Error::success();
}

void ControlServer::stop() {
  {
    std::lock_guard<std::mutex> lock(srv_mu_);
    if (passive_) {
      passive_ = false;
      if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
      }
      if (owner_pid_ == static_cast<int32_t>(getpid())) {
        removeDescriptorFiles();
      }
      socket_path_.clear();
      desc_path_.clear();
      owner_pid_ = 0;
      return;
    }
  }

  std::unique_ptr<std::thread> thread_to_join;
  int wake_w = -1;
  {
    std::lock_guard<std::mutex> lock(srv_mu_);
    if (!running_.exchange(false, std::memory_order_acq_rel)) {
      return;
    }
    wake_w = wake_pipe_[1];
    thread_to_join = std::move(server_thread_);
  }

  if (wake_w >= 0) {
    char b = 1;
    ssize_t ignored = write(wake_w, &b, 1);
    (void)ignored;
  }

  if (thread_to_join && thread_to_join->joinable()) {
    if (thread_to_join->get_id() != std::this_thread::get_id()) {
      thread_to_join->join();
    } else {
      thread_to_join->detach();
    }
  }

  std::lock_guard<std::mutex> lock(srv_mu_);
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
  for (int& pfd : wake_pipe_) {
    if (pfd >= 0) {
      close(pfd);
      pfd = -1;
    }
  }
  if (owner_pid_ == static_cast<int32_t>(getpid())) {
    removeDescriptorFiles();
  }
}

Error ControlServer::startPassive() {
  std::lock_guard<std::mutex> lock(srv_mu_);
  if (running_.load(std::memory_order_acquire) || passive_) {
    return Error::success();
  }

  const int32_t pid = static_cast<int32_t>(getpid());
  owner_pid_ = pid;
  started_at_sec_ = nowEpochSeconds();

  const std::string base_dir =
      cfg_.control_dir.empty() ? defaultControlBaseDir() : cfg_.control_dir;

  if (!cfg_.session_id.empty()) {
    session_id_ = cfg_.session_id;
  } else if (const char* env_sess = std::getenv("LLVMVM_SESSION"); env_sess && *env_sess) {
    session_id_ = env_sess;
  } else {
    session_id_ = "session-" + std::to_string(pid) + "-" + std::to_string(nowEpochMillis());
  }
  setenv("LLVMVM_SESSION", session_id_.c_str(), 0);

  session_dir_ = base_dir + "/" + session_id_;
  std::error_code ec;
  std::filesystem::create_directories(session_dir_, ec);
  if (ec) {
    return Error::make(ErrorCode::IOError,
                       "failed to create control session dir '" + session_dir_ +
                           "': " + ec.message());
  }
  chmod(session_dir_.c_str(), 0700);

  socket_path_ = session_dir_ + "/proc-" + std::to_string(pid) + ".sock";
  desc_path_ = session_dir_ + "/proc-" + std::to_string(pid) + ".json";

  if (socket_path_.size() >= sizeof(sockaddr_un::sun_path)) {
    return Error::make(ErrorCode::InvalidArgument,
                       "control socket path exceeds sun_path limit: " + socket_path_);
  }

  unlink(socket_path_.c_str());

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("ControlServer socket() failed: ") + std::strerror(errno));
  }
  if (fd < 3) {
    int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    if (moved < 0) {
      int err = errno;
      close(fd);
      return Error::make(ErrorCode::IOError,
                         std::string("ControlServer fcntl(F_DUPFD_CLOEXEC) failed: ") +
                             std::strerror(err));
    }
    close(fd);
    fd = moved;
  }

  struct sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, socket_path_.c_str(), sizeof(addr.sun_path) - 1);

  if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    close(fd);
    return Error::make(ErrorCode::IOError,
                       "ControlServer bind(" + socket_path_ + ") failed: " + std::strerror(err));
  }
  chmod(socket_path_.c_str(), 0600);

  if (listen(fd, 32) != 0) {
    int err = errno;
    close(fd);
    unlink(socket_path_.c_str());
    return Error::make(ErrorCode::IOError,
                       std::string("ControlServer listen() failed: ") + std::strerror(err));
  }

  listen_fd_ = fd;
  passive_ = true;
  deferred_for_zygote_ = false;
  running_.store(false, std::memory_order_release);
  setenv("LLVMVM_CONTROL_SOCK", socket_path_.c_str(), 0);
  writeDescriptorFile();
  return Error::success();
}

int ControlServer::listenFd() const {
  std::lock_guard<std::mutex> lock(srv_mu_);
  return listen_fd_;
}

void ControlServer::handleIncomingClient(int timeout_ms) {
  int lfd = -1;
  {
    std::lock_guard<std::mutex> lock(srv_mu_);
    if (!passive_ || listen_fd_ < 0) return;
    lfd = listen_fd_;
  }

  if (timeout_ms <= 0) timeout_ms = 1000;
  while (true) {
    int cfd = accept4(lfd, nullptr, nullptr, SOCK_CLOEXEC);
    if (cfd < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      break;
    }

    std::string line;
    if (readLineWithTimeout(cfd, line, timeout_ms) && !line.empty()) {
      std::string resp = handleJsonRpcRequest(line);
      resp.push_back('\n');
      (void)sendAll(cfd, resp, timeout_ms);
    }
    close(cfd);
  }
}

void ControlServer::stopPassive() {
  std::lock_guard<std::mutex> lock(srv_mu_);
  if (!passive_) return;
  passive_ = false;
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
  if (owner_pid_ == static_cast<int32_t>(getpid())) {
    removeDescriptorFiles();
  }
  socket_path_.clear();
  desc_path_.clear();
  owner_pid_ = 0;
}

void ControlServer::beforeFork() {
  srv_mu_.lock();
}

void ControlServer::afterForkParent() {
  srv_mu_.unlock();
}

void ControlServer::afterForkChild() {
  // CRITICAL: In a forked child, only the calling thread exists. The parent's acceptLoop
  // thread is gone; destroying a joinable std::thread would call std::terminate() and
  // detaching a non-existent pthread_t can crash glibc. Release the dead thread wrapper!
  if (server_thread_) {
    (void)server_thread_.release();
  }

  // Close inherited parent FDs WITHOUT unlinking the parent's .sock or .json files!
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
  for (int& pfd : wake_pipe_) {
    if (pfd >= 0) {
      close(pfd);
      pfd = -1;
    }
  }

  const bool was_passive = passive_;
  passive_ = false;
  if (was_passive) {
    running_.store(false, std::memory_order_release);
    deferred_for_zygote_ = false;
    socket_path_.clear();
    desc_path_.clear();
    owner_pid_ = 0;
    srv_mu_.unlock();
    return;
  }

  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  const bool was_deferred_zygote = deferred_for_zygote_;
  deferred_for_zygote_ = false;
  if (was_deferred_zygote) {
    after_zygote_fork_ = true;
    cfg_.role = ProcessRole::Standalone;
    cfg_.guest_argv.clear();
  }
  socket_path_.clear();
  desc_path_.clear();
  owner_pid_ = 0;

  srv_mu_.unlock();

  // Spawn a brand-new ControlServer bound to proc-<child_pid>.sock in the child!
  if (was_running || was_deferred_zygote) {
    (void)start();
  }
}

void ControlServer::updateProcessDescriptor() {
  std::lock_guard<std::mutex> lock(srv_mu_);
  if (desc_path_.empty()) return;
  writeDescriptorFile();
}

void ControlServer::writeDescriptorFile() {
  if (desc_path_.empty()) return;
  const ProcessRole cur_role = detectCurrentRole();
  last_written_role_.store(cur_role, std::memory_order_release);
  json::Value obj = json::Value::object();
  obj["pid"] = static_cast<int64_t>(getpid());
  obj["ppid"] = static_cast<int64_t>(getppid());
  obj["session_id"] = session_id_;
  obj["role"] = std::string(processRoleToString(cur_role));
  obj["socket_path"] = socket_path_;
  obj["manifest_path"] = cfg_.manifest_path;
  obj["cmdline"] = readSelfCmdline();
  obj["started_at"] = started_at_sec_;
  obj["epoch"] = hotswap_ ? hotswap_->currentEpoch() : uint64_t{0};
  obj["swaps"] = hotswap_ ? hotswap_->totalSwapCount() : uint64_t{0};
  obj["loaded_modules"] = metadata_ ? static_cast<uint64_t>(metadata_->moduleCount()) : uint64_t{0};

  const std::string payload = json::dump(obj, 2) + "\n";
  const std::string tmp_path = desc_path_ + ".tmp";
  int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return;
  ssize_t written = write(fd, payload.data(), payload.size());
  close(fd);
  if (written == static_cast<ssize_t>(payload.size())) {
    rename(tmp_path.c_str(), desc_path_.c_str());
  } else {
    unlink(tmp_path.c_str());
  }
}

void ControlServer::removeDescriptorFiles() {
  if (!socket_path_.empty()) unlink(socket_path_.c_str());
  if (!desc_path_.empty()) unlink(desc_path_.c_str());
}

void ControlServer::acceptLoop() {
  while (running_.load(std::memory_order_acquire)) {
    struct pollfd pfds[2] = {
        {listen_fd_, POLLIN, 0},
        {wake_pipe_[0], POLLIN, 0},
    };
    const ProcessRole last_role = last_written_role_.load(std::memory_order_acquire);
    const int timeout_ms = (after_zygote_fork_ && last_role == ProcessRole::Zygote) ? 50 : 250;
    int pr = poll(pfds, 2, timeout_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      // Refresh descriptor if Chromium updated /proc/self/cmdline after Zygote fork().
      if (detectCurrentRole() != last_written_role_.load(std::memory_order_acquire)) {
        updateProcessDescriptor();
      }
      continue;
    }
    if (pfds[1].revents & POLLIN) {
      // Shutdown wake signal.
      break;
    }
    if (pfds[0].revents & POLLIN) {
      int cfd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
      if (cfd < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      handleClient(cfd);
      close(cfd);
    }
  }
}

void ControlServer::handleClient(int client_fd) {
  // Handle one or more newline-delimited JSON-RPC 2.0 requests on this connection.
  while (running_.load(std::memory_order_acquire)) {
    std::string line;
    if (!readLineWithTimeout(client_fd, line, 10000)) {
      break;
    }
    if (line.empty()) continue;
    std::string resp = handleJsonRpcRequest(line);
    resp.push_back('\n');
    if (!sendAll(client_fd, resp, 10000)) {
      break;
    }
    // Check immediately if client closed or sent another request; avoid lingering idle conn.
    struct pollfd pfd {client_fd, POLLIN, 0};
    int pr = poll(&pfd, 1, 5);
    if (pr <= 0 || (pfd.revents & (POLLHUP | POLLERR))) {
      break;
    }
  }
}

std::string ControlServer::handleJsonRpcRequest(std::string_view line) {
  auto parsed = json::parse(line);
  if (!parsed.ok() || !parsed.value().isObject()) {
    return makeJsonRpcError(json::Value(nullptr), -32700,
                            parsed.ok() ? "request must be a JSON object"
                                        : parsed.error().message);
  }
  const auto& req = parsed.value();
  json::Value id = req.get("id") ? *req.get("id") : json::Value(nullptr);
  const auto* method_val = req.get("method");
  if (!method_val || !method_val->isString()) {
    return makeJsonRpcError(id, -32600, "missing string 'method'");
  }
  const std::string& method = method_val->asString();
  const json::Value empty_params = json::Value::object();
  const json::Value& params = req.get("params") ? *req.get("params") : empty_params;

  // --- symbolize ---
  if (method == "symbolize") {
    const auto* addrs = params.get("addresses");
    if (!addrs || !addrs->isArray()) {
      return makeJsonRpcError(id, -32602, "symbolize requires an 'addresses' array");
    }
    json::Value frames = json::Value::array();
    for (const auto& a : addrs->asArray()) {
      // "0x..." is hexadecimal and plain digits are decimal. Anything else, e.g. an address
      // pasted without its prefix, is tried as hexadecimal.
      if (!a.isString() || a.asString().empty()) {
        return makeJsonRpcError(id, -32602, "symbolize addresses must be non-empty strings");
      }
      const std::string& text = a.asString();
      const bool decimal = text.find_first_not_of("0123456789") == std::string::npos;
      char* parsed_end = nullptr;
      errno = 0;
      const uint64_t address = std::strtoull(text.c_str(), &parsed_end, decimal ? 10 : 16);
      if (*parsed_end != '\0' || errno != 0) {
        return makeJsonRpcError(id, -32602, "symbolize: invalid address '" + text + "'");
      }
      char hex[24];
      std::snprintf(hex, sizeof(hex), "0x%llx", static_cast<unsigned long long>(address));
      auto sym = symbolizer_ ? symbolizer_(address) : std::nullopt;
      json::Value f = json::Value::object();
      f["address"] = std::string(hex);
      f["found"] = sym.has_value();
      f["symbol"] = sym ? sym->symbol : std::string();
      f["demangled"] = sym ? sym->demangled : std::string();
      f["offset"] = sym ? sym->offset : uint64_t{0};
      f["module"] = sym ? sym->module : std::string();
      f["generation"] = static_cast<uint64_t>(sym ? sym->generation : 0);
      frames.asArrayMut().push_back(std::move(f));
    }
    json::Value res = json::Value::object();
    res["pid"] = static_cast<int64_t>(getpid());
    res["frames"] = std::move(frames);
    return makeJsonRpcResult(id, std::move(res));
  }

  // --- status / ping ---
  if (method == "status" || method == "ping") {
    json::Value res = json::Value::object();
    res["pid"] = static_cast<int64_t>(getpid());
    res["ppid"] = static_cast<int64_t>(getppid());
    res["session_id"] = session_id_;
    res["role"] = std::string(processRoleToString(detectCurrentRole()));
    res["socket_path"] = socket_path_;
    res["manifest_path"] = cfg_.manifest_path;
    res["cmdline"] = readSelfCmdline();
    res["started_at"] = started_at_sec_;
    res["epoch"] = hotswap_ ? hotswap_->currentEpoch() : uint64_t{0};
    res["swaps"] = hotswap_ ? hotswap_->totalSwapCount() : uint64_t{0};
    res["loaded_modules"] = metadata_ ? static_cast<uint64_t>(metadata_->moduleCount()) : uint64_t{0};
    res["symbol_count"] = metadata_ ? static_cast<uint64_t>(metadata_->symbolCount()) : uint64_t{0};
    updateProcessDescriptor();
    return makeJsonRpcResult(id, res);
  }

  // --- inspect ---
  if (method == "inspect") {
    if (!metadata_) {
      return makeJsonRpcError(id, -32000, "MetadataStore unavailable");
    }
    std::string what = "summary";
    if (const auto* w = params.get("what"); w && w->isString()) {
      what = w->asString();
    }

    std::string raw_json;
    if (what == "modules") {
      raw_json = metadata_->toJsonModules();
    } else if (what == "symbol") {
      const auto* n = params.get("name");
      if (!n || !n->isString()) return makeJsonRpcError(id, -32602, "missing params.name");
      raw_json = metadata_->toJsonSymbol(n->asString());
    } else if (what == "module" || what == "metadata") {
      const auto* m = params.get("id") ? params.get("id") : params.get("module_id");
      if (!m || !m->isString()) return makeJsonRpcError(id, -32602, "missing params.id");
      raw_json = metadata_->toJsonModuleDetail(m->asString());
    } else if (what == "type" || what == "types") {
      const auto* t = params.get("name");
      raw_json = metadata_->toJsonType(t && t->isString() ? t->asString() : "");
    } else if (what == "deps") {
      const auto* s = params.get("symbol") ? params.get("symbol") : params.get("name");
      if (!s || !s->isString()) return makeJsonRpcError(id, -32602, "missing params.symbol");
      raw_json = metadata_->toJsonDependencies(s->asString());
    } else {
      json::Value summary = json::Value::object();
      summary["pid"] = static_cast<int64_t>(getpid());
      summary["role"] = std::string(processRoleToString(detectCurrentRole()));
      summary["session_id"] = session_id_;
      summary["epoch"] = hotswap_ ? hotswap_->currentEpoch() : uint64_t{0};
      summary["swaps"] = hotswap_ ? hotswap_->totalSwapCount() : uint64_t{0};
      summary["loaded_modules"] = static_cast<uint64_t>(metadata_->moduleCount());
      summary["symbol_count"] = static_cast<uint64_t>(metadata_->symbolCount());
      return makeJsonRpcResult(id, summary);
    }

    // Splice pre-serialized JSON directly without round-tripping through json::parse()
    // (critical at scale where `inspect --modules` produces multi-megabyte JSON).
    std::string out;
    out.reserve(raw_json.size() + 48);
    out.append("{\"jsonrpc\":\"2.0\",\"id\":");
    out.append(json::dump(id));
    out.append(",\"result\":");
    out.append(raw_json);
    out.push_back('}');
    return out;
  }

  // --- swap ---
  if (method == "swap") {
    if (!hotswap_) {
      return makeJsonRpcError(id, -32000, "HotswapManager unavailable");
    }
    std::vector<SwapModuleInput> inputs;
    if (const auto* mods = params.get("modules"); mods && mods->isArray()) {
      for (const auto& item : mods->asArray()) {
        if (!item.isObject()) continue;
        SwapModuleInput in;
        if (const auto* mid = item.get("module_id"); mid && mid->isString()) {
          in.module_id = mid->asString();
        }
        if (const auto* bp = item.get("bitcode_path"); bp && bp->isString()) {
          in.bitcode_path = bp->asString();
        }
        if (const auto* sm = item.get("sub_module_index"); sm && sm->isNumber()) {
          in.sub_module_index = static_cast<uint32_t>(sm->asUint());
        }
        if (const auto* pin = item.get("pin_sub_module"); pin && pin->isBool()) {
          in.pin_sub_module = pin->asBool();
        }
        inputs.push_back(std::move(in));
      }
    } else if (const auto* bp = params.get("bitcode_path"); bp && bp->isString()) {
      SwapModuleInput in;
      in.bitcode_path = bp->asString();
      if (const auto* mid = params.get("module_id"); mid && mid->isString()) {
        in.module_id = mid->asString();
      }
      if (const auto* sm = params.get("sub_module_index"); sm && sm->isNumber()) {
        in.sub_module_index = static_cast<uint32_t>(sm->asUint());
      }
      if (const auto* pin = params.get("pin_sub_module"); pin && pin->isBool()) {
        in.pin_sub_module = pin->asBool();
      }
      inputs.push_back(std::move(in));
    }

    if (inputs.empty()) {
      return makeJsonRpcError(id, -32602, "swap requires params.modules[] or params.bitcode_path");
    }

    SwapOptions opts;
    opts.run_new_ctors = !passive_;
    if (const auto* v = params.get("run_new_ctors"); v && v->isBool()) {
      opts.run_new_ctors = v->asBool();
    }
    if (const auto* v = params.get("allow_state_reset"); v && v->isBool()) {
      opts.allow_state_reset = v->asBool();
    }
    if (const auto* v = params.get("force_breaking"); v && v->isBool()) {
      opts.force_breaking = v->asBool();
    }
    if (const auto* v = params.get("parallel_compile"); v && v->isBool()) {
      opts.parallel_compile = v->asBool();
    }
    if (const auto* v = params.get("codegen_opt_level"); v && v->isNumber()) {
      opts.codegen_opt_level = static_cast<uint8_t>(v->asUint());
    }
    if (const auto* v = params.get("tier"); v && v->isNumber()) {
      int64_t t = v->asInt();
      if (t == 0) opts.target_tier = Tier::Tier0Interp;
      else if (t == 1) opts.target_tier = Tier::Tier1Jit;
    }

    auto res = hotswap_->swapModules(inputs, opts);
    if (res.ok && post_swap_cb_) {
      std::vector<std::string> swapped_paths;
      swapped_paths.reserve(inputs.size());
      for (const auto& in : inputs) {
        if (!in.bitcode_path.empty()) swapped_paths.push_back(in.bitcode_path);
      }
      post_swap_cb_(swapped_paths, res);
    }
    updateProcessDescriptor();
    return makeJsonRpcResult(id, swapResultToJson(res));
  }

  // --- rollback ---
  if (method == "rollback") {
    if (!hotswap_) {
      return makeJsonRpcError(id, -32000, "HotswapManager unavailable");
    }
    const auto* mid = params.get("module_id");
    if (!mid || !mid->isString() || mid->asString().empty()) {
      return makeJsonRpcError(id, -32602, "rollback requires params.module_id");
    }
    GenerationId gen = 0;
    if (const auto* g = params.get("generation"); g && g->isNumber()) {
      gen = static_cast<GenerationId>(g->asUint());
    }
    auto res = hotswap_->rollbackModule(mid->asString(), gen);
    updateProcessDescriptor();
    return makeJsonRpcResult(id, swapResultToJson(res));
  }

  // --- tier ---
  if (method == "tier") {
    if (!hotswap_) {
      return makeJsonRpcError(id, -32000, "HotswapManager unavailable");
    }
    const auto* re = params.get("symbol_regex");
    const auto* tv = params.get("tier");
    if (!re || !re->isString() || !tv || !tv->isNumber()) {
      return makeJsonRpcError(id, -32602, "tier requires params.symbol_regex and params.tier");
    }
    const int64_t t = tv->asInt();
    if (t != 0 && t != 1) {
      return makeJsonRpcError(id, -32602, "tier must be 0 or 1");
    }
    Tier target = (t == 0) ? Tier::Tier0Interp : Tier::Tier1Jit;
    auto sw = hotswap_->setTierForPattern(re->asString(), target);
    if (!sw.ok()) {
      return makeJsonRpcError(id, -32001, sw.error().message);
    }
    updateProcessDescriptor();
    json::Value res = json::Value::object();
    res["ok"] = true;
    res["switched_count"] = static_cast<uint64_t>(sw.value());
    res["tier"] = t;
    res["epoch"] = hotswap_->currentEpoch();
    return makeJsonRpcResult(id, res);
  }

  // --- preload_warmset ---
  if (method == "preload_warmset") {
    if (!preload_warmset_cb_) {
      return makeJsonRpcError(id, -32000,
                              "preload_warmset is only supported on passive pre-main zygotes");
    }
    std::vector<std::string> paths;
    std::vector<std::string> modules;
    std::vector<std::string> symbols;
    if (const auto* p = params.get("path"); p && p->isString() && !p->asString().empty()) {
      paths.push_back(p->asString());
    }
    if (const auto* d = params.get("dir"); d && d->isString() && !d->asString().empty()) {
      paths.push_back(d->asString());
    }
    if (const auto* ps = params.get("paths"); ps && ps->isArray()) {
      for (const auto& item : ps->asArray()) {
        if (item.isString() && !item.asString().empty()) {
          paths.push_back(item.asString());
        }
      }
    }
    if (const auto* ms = params.get("modules"); ms && ms->isArray()) {
      for (const auto& item : ms->asArray()) {
        if (item.isString() && !item.asString().empty()) {
          modules.push_back(item.asString());
        }
      }
    }
    if (const auto* ss = params.get("symbols"); ss && ss->isArray()) {
      for (const auto& item : ss->asArray()) {
        if (item.isString() && !item.asString().empty()) {
          symbols.push_back(item.asString());
        }
      }
    }
    bool reload_manifest = false;
    if (const auto* rm = params.get("reload_manifest"); rm && rm->isBool()) {
      reload_manifest = rm->asBool();
    }
    if (paths.empty() && modules.empty() && symbols.empty() && !reload_manifest) {
      return makeJsonRpcError(
          id, -32602,
          "preload_warmset requires params.path, params.paths, params.dir, params.modules, "
          "params.symbols, or params.reload_manifest");
    }

    auto res = preload_warmset_cb_(paths, modules, symbols, reload_manifest);
    if (!res.ok()) {
      return makeJsonRpcError(id, -32001, res.error().message);
    }
    updateProcessDescriptor();
    const auto& s = res.value();
    json::Value out = json::Value::object();
    out["ok"] = true;
    out["requested_modules"] = static_cast<uint64_t>(s.requested_modules);
    out["matched_modules"] = static_cast<uint64_t>(s.matched_modules);
    out["materialized_modules"] = static_cast<uint64_t>(s.materialized_modules);
    out["linked_modules"] = static_cast<uint64_t>(s.linked_modules);
    out["upgraded_slots"] = static_cast<uint64_t>(s.upgraded_slots);
    out["skipped_errors"] = static_cast<uint64_t>(s.skipped_errors);
    out["elapsed_ms"] = std::round(s.elapsed_ms * 100.0) / 100.0;
    out["manifest_reloaded"] = s.manifest_reloaded;
    return makeJsonRpcResult(id, std::move(out));
  }

  // --- save_warmset ---
  if (method == "save_warmset") {
    if (!save_warmset_cb_) {
      return makeJsonRpcError(id, -32000, "save_warmset is unavailable");
    }
    const auto* p = params.get("path");
    if (!p || !p->isString() || p->asString().empty() ||
        p->asString().find('\0') != std::string::npos) {
      return makeJsonRpcError(id, -32602, "save_warmset requires a valid non-empty params.path");
    }
    size_t min_modules = 1;
    if (const auto* mm = params.get("min_modules"); mm) {
      if (!mm->isNumber() || mm->asInt() < 0) {
        return makeJsonRpcError(id, -32602, "save_warmset params.min_modules must be >= 0");
      }
      min_modules = static_cast<size_t>(mm->asUint());
    }

    auto res = save_warmset_cb_(p->asString(), min_modules);
    if (!res.ok()) {
      return makeJsonRpcError(id, -32001, res.error().message);
    }
    const auto& s = res.value();
    json::Value out = json::Value::object();
    out["ok"] = true;
    out["path"] = s.path;
    out["modules"] = static_cast<uint64_t>(s.modules);
    out["symbols"] = static_cast<uint64_t>(s.symbols);
    out["saved"] = s.saved;
    out["elapsed_ms"] = std::round(s.elapsed_ms * 100.0) / 100.0;
    return makeJsonRpcResult(id, std::move(out));
  }

  // --- demand_compile ---
  if (method == "demand_compile") {
    if (!demand_compile_cb_) {
      return makeJsonRpcError(id, -32000, "demand_compile is unavailable");
    }
    const auto* rel_v = params.get("rel_obj_path");
    if (!rel_v || !rel_v->isString() || rel_v->asString().empty()) {
      return makeJsonRpcError(id, -32602, "demand_compile requires params.rel_obj_path");
    }
    const std::string& rel_str = rel_v->asString();
    if (rel_str.find('\0') != std::string::npos || rel_str[0] == '/') {
      return makeJsonRpcError(id, -32602, "demand_compile requires a safe relative rel_obj_path");
    }
    for (const auto& comp : std::filesystem::path(rel_str)) {
      if (comp == "..") {
        return makeJsonRpcError(id, -32602, "demand_compile rejects path traversal in rel_obj_path");
      }
    }
    // Reject client-supplied path/command overrides: server uses only its own TSV & manifest.
    if (params.get("command") || params.get("source_file") ||
        params.get("out_dir") || params.get("overlay_dir")) {
      return makeJsonRpcError(
          id, -32602,
          "demand_compile does not accept client-specified command, source_file, out_dir, or overlay_dir");
    }

    DemandCompileRequest req;
    req.rel_obj_path = rel_str;

    auto res = demand_compile_cb_(req);
    if (!res.ok()) {
      return makeJsonRpcError(id, -32001, res.error().message);
    }
    const auto& s = res.value();
    json::Value out = json::Value::object();
    out["ok"] = true;
    out["rel_obj_path"] = s.rel_obj_path;
    out["output_path"] = s.output_path;
    out["compiled"] = s.compiled;
    out["elapsed_ms"] = std::round(s.elapsed_ms * 100.0) / 100.0;
    return makeJsonRpcResult(id, std::move(out));
  }

  // --- reclaim ---
  if (method == "reclaim") {
    if (!hotswap_) {
      return makeJsonRpcError(id, -32000, "HotswapManager unavailable");
    }
    bool force = false;
    if (const auto* f = params.get("force_scan"); f && f->isBool()) {
      force = f->asBool();
    }
    size_t freed = hotswap_->tryReclaim(force);
    json::Value res = json::Value::object();
    res["ok"] = true;
    res["reclaimed_count"] = static_cast<uint64_t>(freed);
    return makeJsonRpcResult(id, res);
  }

  return makeJsonRpcError(id, -32601, "unknown method: " + method);
}

// ===========================================================================
// ControlClient
// ===========================================================================

std::vector<ProcessDescriptor> ControlClient::listProcesses(
    const std::string& control_base_dir,
    const std::string& session_filter) {
  std::vector<ProcessDescriptor> out;
  const std::string base =
      control_base_dir.empty() ? defaultControlBaseDir() : control_base_dir;

  std::error_code ec;
  if (!std::filesystem::exists(base, ec)) return out;

  for (const auto& sess_entry : std::filesystem::directory_iterator(base, ec)) {
    if (!sess_entry.is_directory(ec)) continue;
    const std::string sess_name = sess_entry.path().filename().string();
    if (!session_filter.empty() && sess_name != session_filter) continue;

    for (const auto& file_entry : std::filesystem::directory_iterator(sess_entry.path(), ec)) {
      const auto fname = file_entry.path().filename().string();
      if (!fname.starts_with("proc-") || !fname.ends_with(".json")) continue;

      std::ifstream f(file_entry.path());
      if (!f) continue;
      std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      auto parsed = json::parse(content);
      if (!parsed.ok() || !parsed.value().isObject()) continue;
      const auto& obj = parsed.value();

      ProcessDescriptor pd;
      if (const auto* v = obj.get("pid")) pd.pid = static_cast<int32_t>(v->asInt());
      if (const auto* v = obj.get("ppid")) pd.ppid = static_cast<int32_t>(v->asInt());
      if (const auto* v = obj.get("session_id")) pd.session_id = v->asString();
      if (pd.session_id.empty()) pd.session_id = sess_name;
      if (const auto* v = obj.get("role")) pd.role = parseProcessRole(v->asString());
      if (const auto* v = obj.get("socket_path")) pd.socket_path = v->asString();
      if (const auto* v = obj.get("manifest_path")) pd.manifest_path = v->asString();
      if (const auto* v = obj.get("cmdline")) pd.cmdline = v->asString();
      if (const auto* v = obj.get("started_at")) pd.started_at_epoch_sec = v->asUint();
      if (const auto* v = obj.get("epoch")) pd.epoch = v->asUint();
      if (const auto* v = obj.get("swaps")) pd.swaps = v->asUint();
      if (const auto* v = obj.get("loaded_modules")) pd.loaded_modules = v->asUint();

      // Skip stale descriptors from dead processes.
      if (!isPidAlive(pd.pid)) continue;
      if (pd.socket_path.empty() || !std::filesystem::exists(pd.socket_path, ec)) continue;

      out.push_back(std::move(pd));
    }
  }

  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    if (a.session_id != b.session_id) return a.session_id < b.session_id;
    return a.pid < b.pid;
  });
  return out;
}

Result<std::string> ControlClient::sendRequest(const std::string& socket_path,
                                               const std::string& json_request,
                                               int timeout_ms) {
  if (socket_path.empty() || socket_path.size() >= sizeof(sockaddr_un::sun_path)) {
    return Error::make(ErrorCode::InvalidArgument, "invalid Unix socket path: " + socket_path);
  }

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return Error::make(ErrorCode::IOError,
                       std::string("socket() failed: ") + std::strerror(errno));
  }

  struct sockaddr_un addr {};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

  if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
    int err = errno;
    close(fd);
    return Error::make(ErrorCode::IOError,
                       "connect(" + socket_path + ") failed: " + std::strerror(err));
  }

  std::string payload = json_request;
  if (payload.empty() || payload.back() != '\n') payload.push_back('\n');

  if (!sendAll(fd, payload, timeout_ms)) {
    close(fd);
    return Error::make(ErrorCode::IOError, "failed to send request to " + socket_path);
  }

  std::string resp;
  if (!readLineWithTimeout(fd, resp, timeout_ms)) {
    close(fd);
    return Error::make(ErrorCode::IOError, "timed out waiting for response from " + socket_path);
  }

  close(fd);
  return resp;
}

}  // namespace llvmvm::hotswap
