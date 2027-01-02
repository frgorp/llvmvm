#include "llvmvm/vm/zygote_fd_util.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <climits>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_set>
#include <utility>

#include "llvmvm/jit/jit_engine.h"

namespace llvmvm {
namespace {

using Clock = std::chrono::steady_clock;

int openNullAboveStdio() {
  int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
  if (fd < 0 || fd >= 3) return fd;
  int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
  close(fd);
  return moved;
}

// Use per-call nonblocking I/O: a poll wakeup doesn't guarantee sendmsg won't block.
bool waitReady(int sock, short events, Clock::time_point deadline) {
  while (true) {
    auto now = Clock::now();
    if (now >= deadline) return false;
    auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
    pollfd pfd{sock, events, 0};
    int n = poll(&pfd, 1, ms > INT_MAX ? INT_MAX : static_cast<int>(ms));
    if (n < 0 && errno == EINTR) continue;
    return n > 0 && (pfd.revents & events);
  }
}

bool recvChunk(int sock, size_t expected, std::vector<InheritedFd>& out,
               Clock::time_point deadline) {
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kFdChunkSize)] = {};
  uint8_t marker = 0;
  iovec iov{&marker, 1};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof(control);
  while (true) {
    if (!waitReady(sock, POLLIN, deadline)) return false;
    ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (n != 1) return false;
    break;
  }

  // Even on MSG_CTRUNC, every descriptor the kernel did deliver must be closed.
  const size_t before = out.size();
  for (auto* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
    if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
    size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
    for (size_t i = 0; i < count; ++i) {
      int fd;
      std::memcpy(&fd, CMSG_DATA(cm) + i * sizeof(int), sizeof(fd));
      out.push_back({fd, -1});
    }
  }
  return !(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) && marker == expected &&
         out.size() - before == expected;
}

}  // namespace

void closeInheritedFds(std::vector<InheritedFd>& fds) {
  for (auto& f : fds) {
    if (f.owned && f.src_fd >= 0) close(f.src_fd);
  }
  fds.clear();
}

bool collectInheritedFds(int exclude_sock_fd, const bool std_closed[3],
                         std::vector<InheritedFd>& out) {
  closeInheritedFds(out);
  for (int i = 0; i < 3; ++i) {
    int flags = fcntl(i, F_GETFD);
    bool substitute = std_closed[i] || i == exclude_sock_fd || flags < 0 || (flags & FD_CLOEXEC);
    int fd = substitute ? openNullAboveStdio() : i;
    if (fd < 0) {
      closeInheritedFds(out);
      return false;
    }
    out.push_back({fd, i, substitute});
  }

  DIR* dir = opendir("/proc/self/fd");
  if (!dir) {
    closeInheritedFds(out);
    return false;
  }
  bool ok = false;
  while (true) {
    errno = 0;
    dirent* entry = readdir(dir);
    if (!entry) {
      ok = errno == 0;
      break;
    }
    int fd;
    const char* end = entry->d_name + std::strlen(entry->d_name);
    auto result = std::from_chars(entry->d_name, end, fd);
    if (result.ec != std::errc() || result.ptr != end || fd < 3 ||
        fd == dirfd(dir) || fd == exclude_sock_fd) continue;
    int flags = fcntl(fd, F_GETFD);
    if (flags < 0) break;
    if (flags & FD_CLOEXEC) continue;
    if (out.size() >= kMaxZygoteFds) break;
    out.push_back({fd, fd, false});
  }
  closedir(dir);
  if (!ok) closeInheritedFds(out);
  return ok;
}

bool sendFdsChunked(int sock, const std::vector<InheritedFd>& fds,
                    Clock::time_point deadline) {
  if (fds.size() > kMaxZygoteFds) return false;
  for (size_t off = 0; off < fds.size(); off += kFdChunkSize) {
    size_t count = std::min<size_t>(kFdChunkSize, fds.size() - off);
    uint8_t marker = static_cast<uint8_t>(count);
    iovec iov{&marker, 1};
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * kFdChunkSize)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = CMSG_SPACE(sizeof(int) * count);
    auto* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * count);
    for (size_t i = 0; i < count; ++i) {
      std::memcpy(CMSG_DATA(cm) + i * sizeof(int), &fds[off + i].src_fd, sizeof(int));
    }
    while (true) {
      if (!waitReady(sock, POLLOUT, deadline)) return false;
      ssize_t n = sendmsg(sock, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
      if (n != 1) return false;
      break;
    }
  }
  return true;
}

bool recvFdsChunked(int sock, uint32_t count, std::vector<InheritedFd>& out,
                    Clock::time_point deadline) {
  closeInheritedFds(out);
  if (count > kMaxZygoteFds) return false;
  out.reserve(count);
  while (out.size() < count) {
    if (!recvChunk(sock, std::min<size_t>(kFdChunkSize, count - out.size()), out, deadline)) {
      closeInheritedFds(out);
      return false;
    }
  }
  return true;
}

bool installFdsInChild(std::vector<InheritedFd>& fds) {
  auto fail = [&]() {
    closeInheritedFds(fds);
    return false;
  };
  std::unordered_set<int> targets;
  int safe_min = 3;
  for (const auto& f : fds) {
    if (f.src_fd < 0 || f.target_fd < 0 || f.target_fd == INT_MAX ||
        !targets.insert(f.target_fd).second) return fail();
    safe_min = std::max(safe_min, f.target_fd + 1);
  }
  // Move every source that would be overwritten by any other mapping first.
  for (auto& f : fds) {
    if (f.src_fd == f.target_fd || !targets.contains(f.src_fd)) continue;
    int moved = fcntl(f.src_fd, F_DUPFD_CLOEXEC, safe_min);
    if (moved < 0) return fail();
    close(f.src_fd);
    f.src_fd = moved;
  }
  for (auto& f : fds) {
    if (f.src_fd == f.target_fd) {
      // dup2(fd, fd) would leave the MSG_CMSG_CLOEXEC bit set.
      if (fcntl(f.src_fd, F_SETFD, 0) < 0) return fail();
      f.owned = false;
    } else {
      int rc;
      do {
        rc = dup2(f.src_fd, f.target_fd);
      } while (rc < 0 && errno == EINTR);
      if (rc < 0) return fail();
    }
  }
  closeInheritedFds(fds);
  return true;
}

bool isEligibleSubprocType(std::string_view type_val, bool has_no_sandbox) {
  return type_val == "gpu-process" || type_val == "utility" || type_val == "renderer" ||
         (type_val == "zygote" && has_no_sandbox);
}

Error mergeWarmsetFiles(const std::vector<std::string>& paths, jit::WarmsetData& out) {
  jit::WarmsetData merged;
  std::unordered_set<std::string> modules, symbols;
  for (const auto& path : paths) {
    std::ifstream in(path);
    if (!in) return Error::make(ErrorCode::IOError, "failed to open warmset file '" + path + "'");
    bool saw_header = false;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      if (!saw_header) {
        if (line != "LLVMWS01") {
          return Error::make(ErrorCode::ParseError,
                             "invalid warmset header in '" + path + "' (expected LLVMWS01)");
        }
        saw_header = true;
      } else if (line.size() > 2 && line.starts_with("M ")) {
        auto [it, added] = modules.emplace(line.substr(2));
        if (added) merged.module_canonical_ids.push_back(*it);
      } else if (line.size() > 2 && line.starts_with("S ")) {
        auto [it, added] = symbols.emplace(line.substr(2));
        if (added) merged.resolved_symbols.push_back(*it);
      }
    }
    if (in.bad()) return Error::make(ErrorCode::IOError, "failed to read warmset file '" + path + "'");
    if (!saw_header) return Error::make(ErrorCode::ParseError, "empty warmset file '" + path + "'");
  }
  out = std::move(merged);
  return Error::success();
}

std::vector<std::string> listWarmsetFilesInDir(const std::string& dir) {
  std::vector<std::string> files;
  if (dir.empty()) return files;
  std::error_code ec;
  if (!std::filesystem::is_directory(dir, ec)) return files;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) break;
    std::error_code fec;
    if (!entry.is_regular_file(fec)) continue;
    std::string fname = entry.path().filename().string();
    if (fname.empty() || fname[0] == '.') continue;
    if (!fname.ends_with(".warmset")) continue;
    files.push_back(entry.path().string());
  }
  std::sort(files.begin(), files.end());
  return files;
}

}  // namespace llvmvm
