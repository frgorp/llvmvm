#!/usr/bin/env python3
"""Exercise descendant learning, filtered discovery, and edits during an active wave."""

from __future__ import annotations

import os
import re
import select
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc
from m3_test_zygote import wait_for_socket


GUEST = r"""#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <unistd.h>

extern "C" int descendant_value();

int main(int argc, char** argv) {
  if (argc < 2) return 1;
  if (!std::strcmp(argv[1], "--hold")) {
    if (write(1, "ready\n", 6) != 6) return 2;
    char c;
    return read(0, &c, 1) == 1 ? 0 : 3;
  }
  if (!std::strcmp(argv[1], "--gtest_list_tests")) {
    const char* hint = std::getenv("LLVMVM_GTEST_FILTER_HINT");
    std::printf("list=%s ppid=%d\n", hint ? hint : "none", getppid());
    return 0;
  }
  bool discover = !std::strcmp(argv[1], "--discover");
  if (discover || !std::strcmp(argv[1], "--fork")) {
    pid_t pid = fork();
    if (pid < 0) return 4;
    if (!pid) {
      if (discover) {
        execl(argv[0], argv[0], "--gtest_list_tests", nullptr);
        _exit(127);
      }
      // This is the only call in the first request. No guest exit handler runs.
      _exit(descendant_value() == 41 ? 0 : 5);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) return 6;
    std::printf("root=%d\n", getppid());
    return WEXITSTATUS(status);
  }
  std::printf("value=%d root=%d\n", descendant_value(), getppid());
  return 0;
}
"""


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    with tempfile.TemporaryDirectory(prefix="llvmvm_learn_") as directory:
        tmp = Path(directory)
        base, overlay = tmp / "base", tmp / "overlay"
        overlay.mkdir()
        launcher = tmp / "learn-vm"
        shutil.copy2(bins.llvmvm, launcher)
        manifest = tmp / "learn-vm.llvmvm.manifest"
        main_obj = tc.compile_cxx_bitcode(tc.write_text(tmp / "main.cc", GUEST), base / "main.o")
        relative = Path("obj/nested/value.o")

        def compile_value(value: int, output: Path) -> Path:
            src = tc.write_text(tmp / "value.cc", f'extern "C" int descendant_value() {{ return {value}; }}\n')
            return tc.compile_cxx_bitcode(src, output)

        value_obj = compile_value(41, base / relative)
        tc.run_cmd([bins.llvmvm_index, "-o", manifest, "--base-dir", base, main_obj, value_obj, "-lstdc++"])
        _, _, env = tc.make_session_env(tmp)
        env.update(LLVMVM_PROFILE="1", LLVMVM_CACHE_DIR=str(tmp / "cache"))
        sock = tmp / "learn.sock"
        saved = tmp / "learned.warmset"
        command = [launcher, "zygote", "--manifest", manifest, "--socket", sock,
                   "--overlay-dir", overlay, "--hotswap-on-stale", "--verbose"]

        def start(*extra: str | Path) -> subprocess.Popen:
            return subprocess.Popen([*command, *extra], env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        def stop(process: subprocess.Popen) -> bytes:
            if process.poll() is None:
                process.terminate()
            try:
                _, log = process.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
                raise
            assert process.returncode == 0, log
            return log

        tc.write_text(saved, "LLVMWS01\n")
        server = start("--learn-descendants", "--warmset", saved, "--save-warmset", saved)
        client = dict(env, LLVMVM_TEST_ZYGOTE_SOCK=str(sock))

        def run(*args: str, record: bool = False) -> subprocess.CompletedProcess:
            child_env = dict(client)
            if record:
                child_env["LLVMVM_RECORD_WARMSET_DIR"] = str(tmp / "recorded")
            result = subprocess.run([launcher, *args], env=child_env, timeout=15,
                                    capture_output=True, text=True)
            assert result.returncode == 0, result
            assert f"root={server.pid}" in result.stdout, result
            return result

        def check_value(value: int, reused: bool, record: bool = False) -> None:
            result = run("--single-process-tests", record=record)
            assert f"value={value} " in result.stdout, result
            worker = next((line for line in result.stderr.splitlines()
                           if line.startswith("[llvmvm:worker ")), "")
            assert f"ppid={server.pid} " in worker, result
            assert f"reused_scan={int(reused)} " in worker, result
            for timing in ("accept", "stale", "fork", "ctor_load", "ctor_run", "guest"):
                assert re.search(rf" {timing}=[0-9.]+ms", worker), worker
            assert " bc=0 " in worker, f"expected a completely warm worker: {worker}"

        try:
            wait_for_socket(sock, server)
            run("--fork", "--single-process-tests")
            check_value(41, reused=False, record=True)
            resident = saved.read_text().splitlines()
            assert resident[0] == "LLVMWS01", resident
            for name in ("main.o", "value.o"):
                assert any(s.startswith("M ") and name in s for s in resident), resident
            assert not list(tmp.glob("learned.warmset.tmp.*"))
            snapshots = list((tmp / "recorded").glob("*.warmset"))
            assert len(snapshots) == 1, snapshots
            lines = snapshots[0].read_text().splitlines()
            assert any(s.startswith("M ") and "value.o" in s for s in lines), lines
            assert "S descendant_value" not in lines, lines
            client["LLVMVM_GTEST_FILTER_HINT"] = "OldSuite.*"
            listing = run("--discover", "--gtest_filter=PickSuite.*")
            assert f"list=PickSuite.* ppid={server.pid}" in listing.stdout, listing
            unfiltered = run("--discover")
            assert f"list=none ppid={server.pid}" in unfiltered.stdout, unfiltered
            del client["LLVMVM_GTEST_FILTER_HINT"]

            # Keep another worker alive while testing cache reuse and stale invalidation.
            hold = subprocess.Popen([launcher, "--hold", "--single-process-tests"], env=client,
                                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            try:
                assert select.select([hold.stdout], [], [], 10)[0], "worker never became ready"
                assert hold.stdout.readline() == b"ready\n"
                check_value(41, reused=True)
                # Create a previously absent overlay subtree and atomically replace an object.
                staged = compile_value(65, tmp / "staged.o")
                target = overlay / relative
                target.parent.mkdir(parents=True)
                os.replace(staged, target)
                check_value(65, reused=False)
                check_value(65, reused=True)
                # In-place writes change the object mtime but not the directory mtime.
                staged = compile_value(123, tmp / "staged.o")
                target.write_bytes(staged.read_bytes())
                check_value(123, reused=False)
                out, err = hold.communicate(input=b"x", timeout=10)
                assert hold.returncode == 0, (out, err)
            finally:
                if hold.poll() is None:
                    hold.kill()
                    hold.wait(timeout=5)
            check_value(123, reused=False)
        finally:
            log = stop(server)
        assert b"auto-grew warmset" in log and b"auto-hotswapped" in log, log

        # The saved union alone must cover the first request in a new server.
        server = start("--warmset", saved)
        try:
            wait_for_socket(sock, server)
            check_value(123, reused=False)
        finally:
            stop(server)
    print("PASS: descendant materializations survive _exit; active and idle edits detected")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
