#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "llvmvm/jit/jit_engine.h"
#include "llvmvm/vm/zygote_fd_util.h"
#include "tests/common/test_harness.h"

namespace {

using namespace llvmvm;
using Clock = std::chrono::steady_clock;

// Isolate descriptor mutations (including stdio) from the test harness.
void inChild(void (*test_body)()) {
  pid_t pid = fork();
  ASSERT_TRUE(pid >= 0);
  if (pid == 0) {
    int before = test::currentFailures();
    try {
      test_body();
    } catch (const test::FatalAssertionError&) {
      _exit(1);
    }
    _exit(test::currentFailures() == before ? 0 : 1);
  }
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
}

LLVMVM_TEST(ZygoteFd, RemapCycleAndIdentity) {
  inChild([] {
    for (int i = 3; i <= 5; ++i) close(i);
    int pipe_fds[2];
    ASSERT_EQ(pipe2(pipe_fds, O_CLOEXEC | O_NONBLOCK), 0);
    ASSERT_EQ(pipe_fds[0], 3);
    ASSERT_EQ(pipe_fds[1], 4);
    ASSERT_EQ(open("/dev/null", O_RDWR | O_CLOEXEC), 5);
    std::vector<InheritedFd> fds{{3, 4}, {4, 3}, {5, 5}};
    ASSERT_TRUE(installFdsInChild(fds));
    EXPECT_TRUE(fds.empty());
    for (int i = 3; i <= 5; ++i) EXPECT_EQ(fcntl(i, F_GETFD), 0);
    EXPECT_TRUE(fcntl(4, F_GETFL) & O_NONBLOCK);
    ASSERT_EQ(write(3, "x", 1), 1);
    char c;
    ASSERT_EQ(read(4, &c, 1), 1);
    EXPECT_EQ(c, 'x');
    EXPECT_EQ(read(5, &c, 1), 0);
    close(3);
    EXPECT_EQ(read(4, &c, 1), 0);  // No temporary write end remains.
  });
}

LLVMVM_TEST(ZygoteFd, CollectExecVisibleAndSubstituteClosedStdin) {
  inChild([] {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    int hidden = open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_TRUE(hidden >= 3);
    close(0);
    bool closed[] = {true, false, false};
    std::vector<InheritedFd> fds;
    ASSERT_TRUE(collectInheritedFds(pair[0], closed, fds));
    ASSERT_TRUE(fds.size() >= 4);
    ASSERT_EQ(fds[0].target_fd, 0);
    int null_fd = fds[0].src_fd;
    ASSERT_TRUE(fds[0].owned && null_fd >= 3);
    EXPECT_EQ(fcntl(null_fd, F_GETFD), FD_CLOEXEC);
    EXPECT_EQ(fcntl(null_fd, F_GETFL) & O_ACCMODE, O_RDWR);
    struct stat actual{}, expected{};
    ASSERT_EQ(fstat(null_fd, &actual), 0);
    ASSERT_EQ(stat("/dev/null", &expected), 0);
    EXPECT_EQ(actual.st_rdev, expected.st_rdev);
    bool borrowed = false;
    for (const auto& f : fds) {
      EXPECT_NE(f.src_fd, pair[0]);
      EXPECT_NE(f.src_fd, hidden);
      if (f.src_fd == pair[1]) borrowed = !f.owned && f.target_fd == pair[1];
    }
    EXPECT_TRUE(borrowed);
    closeInheritedFds(fds);
    EXPECT_EQ(fcntl(0, F_GETFD), -1);
    EXPECT_EQ(fcntl(null_fd, F_GETFD), -1);
    EXPECT_EQ(fcntl(pair[1], F_GETFD), 0);
  });
}

LLVMVM_TEST(ZygoteFd, MultipleRightsChunksPreserveStreamBoundary) {
  inChild([] {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    int input = open("/dev/null", O_RDONLY);
    int output = open("/dev/null", O_WRONLY);
    std::vector<InheritedFd> sent, received;
    for (unsigned i = 0; i < 2 * kFdChunkSize + 3; ++i) {
      sent.push_back({i % 2 ? output : input, static_cast<int>(i), false});
    }
    auto deadline = Clock::now() + std::chrono::seconds(2);
    ASSERT_TRUE(sendFdsChunked(pair[0], sent, deadline));
    ASSERT_EQ(write(pair[0], "P", 1), 1);
    ASSERT_TRUE(recvFdsChunked(pair[1], sent.size(), received, deadline));
    ASSERT_EQ(received.size(), sent.size());
    for (size_t i = 0; i < received.size(); ++i) {
      int fd = received[i].src_fd;
      EXPECT_TRUE(received[i].owned);
      EXPECT_EQ(fcntl(fd, F_GETFD), FD_CLOEXEC);
      EXPECT_EQ(fcntl(fd, F_GETFL) & O_ACCMODE, i % 2 ? O_WRONLY : O_RDONLY);
    }
    char c;
    ASSERT_EQ(recv(pair[1], &c, 1, MSG_DONTWAIT), 1);
    EXPECT_EQ(c, 'P');
    closeInheritedFds(received);
  });
}

LLVMVM_TEST(ZygoteFd, RejectTruncationAndClosePartialChunks) {
  inChild([] {
    int pair[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
    int fd = open("/dev/null", O_RDONLY);
    auto deadline = Clock::now() + std::chrono::seconds(2);
    std::vector<InheritedFd> out, full(kFdChunkSize, {fd, 0, false});
    ASSERT_FALSE(recvFdsChunked(pair[1], kMaxZygoteFds + 1, out, deadline));
    ASSERT_FALSE(recvFdsChunked(pair[1], 1, out, Clock::now()));
    ASSERT_TRUE(sendFdsChunked(pair[0], full, deadline));
    // Overfill the second chunk's control buffer. Even truncated rights are live FDs.
    uint8_t marker = kFdChunkSize;
    iovec iov{&marker, 1};
    constexpr size_t bytes = sizeof(int) * (kFdChunkSize + 1);
    alignas(cmsghdr) char control[CMSG_SPACE(bytes)] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    auto* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(bytes);
    for (size_t i = 0; i < bytes; i += sizeof(int)) {
      std::memcpy(CMSG_DATA(cm) + i, &fd, sizeof(fd));
    }
    ASSERT_EQ(sendmsg(pair[0], &msg, 0), 1);
    int next = dup(fd);
    ASSERT_TRUE(next >= 0);
    close(next);
    EXPECT_FALSE(recvFdsChunked(pair[1], 2 * kFdChunkSize, out, deadline));
    EXPECT_TRUE(out.empty());
    EXPECT_EQ(dup(fd), next);
  });
}

LLVMVM_TEST(ZygoteFd, RoleAllowlist) {
  for (bool unsandboxed : {false, true}) {
    for (auto role : {"utility", "gpu-process", "renderer"}) {
      EXPECT_TRUE(isEligibleSubprocType(role, unsandboxed));
    }
    EXPECT_EQ(isEligibleSubprocType("zygote", unsandboxed), unsandboxed);
    for (auto role : {"", "crashpad-handler", "ppapi", "gpu", "unknown"}) {
      EXPECT_FALSE(isEligibleSubprocType(role, unsandboxed));
    }
  }
}

LLVMVM_TEST(ZygoteFd, MergeWarmsetsInOrderAndRejectInvalidFilesAtomically) {
  using File = std::unique_ptr<FILE, decltype([](FILE* file) { fclose(file); })>;
  File base(tmpfile()), extra(tmpfile()), bad(tmpfile());
  ASSERT_TRUE(base && extra && bad);
  auto writeFile = [](FILE* f, const char* text) {
    fputs(text, f);
    fflush(f);
    return "/proc/self/fd/" + std::to_string(fileno(f));
  };
  auto first = writeFile(base.get(), "# base\nLLVMWS01\r\nM z.o\nS z\nM z.o\n");
  auto second = writeFile(extra.get(), "LLVMWS01\nM z.o\nM a.o\nS a\nS z\n");
  auto invalid = writeFile(bad.get(), "LLVMWS00\nM bad\n");
  jit::WarmsetData ws;
  ASSERT_OK(mergeWarmsetFiles({first, second}, ws));
  EXPECT_TRUE(ws.module_canonical_ids == std::vector<std::string>({"z.o", "a.o"}));
  EXPECT_TRUE(ws.resolved_symbols == std::vector<std::string>({"z", "a"}));
  EXPECT_FALSE(mergeWarmsetFiles({first, invalid}, ws).ok());
  EXPECT_EQ(ws.module_canonical_ids.size(), 2u);
}

}  // namespace

LLVMVM_TEST_MAIN()
