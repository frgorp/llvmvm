#!/usr/bin/env python3
"""Verify subprocess delegation, exact descriptor numbers and pipe lifetimes."""

from __future__ import annotations

import os
import select
import shutil
import subprocess
import sys
import tempfile
from contextlib import ExitStack
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc
from m3_test_zygote import wait_for_socket


GUEST = r"""#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" int lazy_helper(int value);

int main(int argc, char** argv) {
  // Materializing the second translation unit after fork must not close inherited
  // descriptors whose numbers were used to map the server's trampoline pools.
  if (argc < 2 || lazy_helper(argc) != argc + 42) return 1;
  int ep = epoll_create1(EPOLL_CLOEXEC);
  if (ep < 0) return 2;
  for (int fd : {3, 4, 5, 6, 7, 8, 9, 10, 100}) {
    epoll_event event{};
    event.events = EPOLLIN;
    if (epoll_ctl(ep, EPOLL_CTL_ADD, fd, &event) != 0) {
      std::fprintf(stderr, "epoll registration failed for fd %d: ", fd);
      std::perror("epoll_ctl");
      return 11;
    }
    if (fcntl(fd, F_GETFD) != 0) return 12;
  }
  close(ep);
  if (!std::strcmp(argv[1], "--single-process-tests")) {
    // A delegated test worker should expose only the subprocess socket to its children.
    if (std::getenv("LLVMVM_TEST_ZYGOTE_SOCK") ||
        !std::getenv("LLVMVM_SUBPROC_ZYGOTE_SOCK")) return 8;
    pid_t pid = fork();
    if (pid < 0) return 9;
    if (pid == 0) {
      char* args[] = {argv[0], const_cast<char*>("--type=utility"), nullptr};
      execv(argv[0], args);
      _exit(127);
    }
    for (int fd = 3; fd <= 10; ++fd) close(fd);
    close(100);
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 10;
    return WEXITSTATUS(status);
  }
  if (!(fcntl(100, F_GETFL) & O_NONBLOCK)) return 3;
  if (write(3, "ready", 5) != 5 || close(3)) return 4;
  // The caller won't write until it sees EOF on fd 3, while this worker is alive.
  if (fcntl(100, F_SETFL, 0)) return 5;
  char c;
  if (read(100, &c, 1) != 1 || c != 'Q') return 6;
  if (write(7, "reply", 5) != 5) return 7;
  std::printf("%s ppid=%ld\n", argv[1], static_cast<long>(getppid()));
  return 0;
}
"""

# Remap in an intermediate process so the test doesn't overwrite its own FDs.
# Move all three sources away from the target numbers before calling dup2.
EXEC = """
import fcntl, os, sys
sources = [int(n) for n in sys.argv[1:4]]
temps = [fcntl.fcntl(fd, fcntl.F_DUPFD_CLOEXEC, 101) for fd in sources]
for fd in sources:
    os.close(fd)
os.dup2(temps[0], 3)
os.dup2(temps[1], 7)
for target in (4, 5, 6, 8, 9, 10, 100):
    os.dup2(temps[2], target)
os.execv(sys.argv[4], sys.argv[4:])
"""


def launch(launcher: Path, env: dict[str, str], args: list[str], expected_ppid: int) -> None:
    with ExitStack() as parent, ExitStack() as child:
        ready_r, ready_w = os.pipe()
        reply_r, reply_w = os.pipe()
        query_r, query_w = os.pipe()
        os.set_blocking(query_r, False)
        for fd in (ready_r, reply_r, query_w):
            parent.callback(os.close, fd)
        sources = (ready_w, reply_w, query_r)
        for fd in sources:
            child.callback(os.close, fd)
        proc = subprocess.Popen(
            [sys.executable, "-c", EXEC, *map(str, sources), str(launcher), *args],
            pass_fds=sources, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        child.close()
        try:
            assert select.select([ready_r], [], [], 10)[0], f"no greeting: {args}"
            greeting = os.read(ready_r, 6)
            if greeting != b"ready":
                out, err = proc.communicate(timeout=5)
                raise AssertionError((args, greeting, proc.returncode, out, err))
            assert select.select([ready_r], [], [], 5)[0], f"write end leaked: {args}"
            assert os.read(ready_r, 1) == b"", args
            os.write(query_w, b"Q")
            out, err = proc.communicate(timeout=10)
            assert proc.returncode == 0, (args, proc.returncode, out, err)
            assert select.select([reply_r], [], [], 5)[0], f"no reply: {args}"
            assert os.read(reply_r, 6) == b"reply", args
            role = "--type=utility" if args[0] == "--single-process-tests" else args[0]
            assert out.strip() == f"{role} ppid={expected_ppid}".encode(), (args, out, err)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=5)


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    with tempfile.TemporaryDirectory(prefix="llvmvm_subproc_") as directory:
        tmp = Path(directory)
        launcher = tmp / "app-vm"
        shutil.copy2(bins.llvmvm, launcher)
        manifest = tmp / "app-vm.llvmvm.manifest"
        src = tc.write_text(tmp / "main.cc", GUEST)
        obj = tc.compile_cxx_bitcode(src, tmp / "main.o", chromium_flags=False)
        helper = tc.write_text(tmp / "helper.cc", 'extern "C" int lazy_helper(int n) { return n + 42; }')
        helper_obj = tc.compile_cxx_bitcode(helper, tmp / "helper.o", chromium_flags=False)
        tc.run_cmd([bins.llvmvm_index, "-o", manifest, "--base-dir", tmp, obj, helper_obj, "-lstdc++"])
        _, _, env = tc.make_session_env(tmp)
        env["LLVMVM_DISABLE_CONTROL"] = "1"
        env["LLVMVM_CACHE_DIR"] = str(tmp / "cache")
        sock = tmp / "zygote.sock"
        base = tc.write_text(tmp / "base.ws", "LLVMWS01\n")
        extra = tc.write_text(tmp / "extra.ws", "LLVMWS01\nS main\n")
        server = subprocess.Popen(
            [launcher, "zygote", "--manifest", manifest, "--socket", sock,
             "--share-subproc-zygote", "--warmset", base, "--extra-warmset", extra],
            env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        )
        try:
            wait_for_socket(sock, server)
            test_env = dict(env, LLVMVM_TEST_ZYGOTE_SOCK=str(sock))
            launch(launcher, test_env, ["--single-process-tests"], server.pid)
            # The first fork populates both objects; later forks reuse the disk cache.
            assert len(list((tmp / "cache").rglob("*.o"))) >= 2
            env["LLVMVM_SUBPROC_ZYGOTE_SOCK"] = str(sock)
            for role in ("utility", "gpu-process", "renderer"):
                launch(launcher, env, [f"--type={role}"], server.pid)
            for flag in ("--no-sandbox", "--no-zygote-sandbox"):
                launch(launcher, env, ["--type=zygote", flag], server.pid)
            # Ineligible roles stay local even with a live socket.
            for role in ("zygote", "crashpad-handler", "ppapi", "unknown"):
                launch(launcher, env, [f"--type={role}"], os.getpid())
            # Explicit opt-out and a failed connection must preserve borrowed FDs locally.
            disabled = dict(env, LLVMVM_SUBPROC_ZYGOTE="0")
            launch(launcher, disabled, ["--type=utility"], os.getpid())
            unavailable = dict(env, LLVMVM_SUBPROC_ZYGOTE_SOCK=str(tmp / "absent.sock"))
            launch(launcher, unavailable, ["--type=utility"], os.getpid())
            assert server.poll() is None
        finally:
            if server.poll() is None:
                server.terminate()
            try:
                server.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
                server.communicate()
        assert server.returncode == 0, server.returncode
    print("PASS: subprocess zygote role routing and multi-FD forwarding")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
