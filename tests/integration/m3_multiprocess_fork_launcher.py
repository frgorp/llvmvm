#!/usr/bin/env python3
"""M3 Exit Gate: fork() + pthread_atfork, --role parent/child independent hotswap, self-discovering /proc/self/exe launcher, & --virtual-exe."""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def wait_json(path: Path, pred, desc: str, timeout: float = 15.0) -> dict:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        if path.exists():
            try:
                last = json.loads(path.read_text())
                if pred(last):
                    return last
            except Exception:
                pass
        time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for {desc}; last={last}")


def test_virtual_exe(bins: tc.BuildBins, tmp: Path) -> None:
    sub = tmp / "virtual_exe"
    sub.mkdir()
    tc.write_text(
        sub / "vexe.cc",
        r"""
#include <cstdio>
#include <unistd.h>

int main() {
  char buf[512] = {0};
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n < 0) return 1;
  buf[n] = '\0';
  std::printf("exe=%s\n", buf);
  return 0;
}
""",
    )
    o = tc.compile_cxx_bitcode(sub / "vexe.cc", sub / "vexe.o")
    man = sub / "vexe.llvmvm.manifest"
    tc.run_cmd([str(bins.llvmvm_index), "-o", str(man), "--base-dir", str(sub), str(o), "-lstdc++"])

    _, _, env = tc.make_session_env(sub, session_id="m3-vexe")
    res = tc.run_cmd(
        [str(bins.llvmvm), "run", "--tier=1", "--no-cache", "--virtual-exe=/fake/out/LlvmVm/chrome", str(man)],
        env=env,
    )
    print(f"[virtual-exe] {res.stdout.strip()}")
    assert res.stdout.strip() == "exe=/fake/out/LlvmVm/chrome", f"Got: {res.stdout!r}"


def test_fork_atfork_and_self_launcher(bins: tc.BuildBins, tmp: Path) -> None:
    sub = tmp / "multiproc"
    sub.mkdir()

    tc.write_text(sub / "role_logic_v1.cc", 'extern "C" const char* role_banner() { return "MP_V1"; }\n')
    tc.write_text(sub / "role_logic_v2.cc", 'extern "C" const char* role_banner() { return "MP_V2_SWAPPED"; }\n')

    # Self-discovering launcher app:
    # - Reads /proc/self/exe
    # - Spawns a background thread (stressing pthread_atfork lock ordering!)
    # - Forks a child (`fork()`): child reports its state to `fork_child.json` (testing pthread_atfork new socket!)
    # - Also spawns a re-execed child via `execve("/proc/self/exe", {exe, "--type=renderer", ...})`
    #   reporting to `exec_child.json` (testing self-discovering launcher + `--role renderer` targeting!)
    # - Parent reports to `parent.json`.
    tc.write_text(
        sub / "mp_main.cc",
        r"""
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;
extern "C" const char* role_banner();

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

static void write_status(const std::string& path, const char* tag, const std::string& exe) {
  std::string tmp_p = path + ".tmp";
  std::ofstream ofs(tmp_p);
  ofs << "{\"tag\":\"" << tag << "\",\"pid\":" << getpid()
      << ",\"banner\":\"" << role_banner() << "\",\"exe\":\"" << exe << "\"}\n";
  ofs.close();
  std::rename(tmp_p.c_str(), path.c_str());
}

int main(int argc, char** argv) {
  std::signal(SIGTERM, on_sig);
  char exe_buf[512] = {0};
  ssize_t n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  std::string self_exe = (n > 0) ? std::string(exe_buf, static_cast<size_t>(n)) : "";

  bool is_renderer = false;
  std::string out_dir;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--type=renderer") == 0) is_renderer = true;
    else if (std::strncmp(argv[i], "--out-dir=", 10) == 0) out_dir = argv[i] + 10;
  }
  if (out_dir.empty()) return 2;

  if (is_renderer) {
    std::string p = out_dir + "/exec_child.json";
    while (!g_stop.load()) {
      write_status(p, "renderer", self_exe);
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    return 0;
  }

  // Start a background thread BEFORE fork() to stress pthread_atfork!
  std::atomic<bool> bg_stop{false};
  std::thread bg([&]() {
    while (!bg_stop.load()) {
      (void)role_banner();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });

  // 1) Test fork() + pthread_atfork (child gets its OWN proc-<child_pid>.sock!)
  pid_t fork_pid = fork();
  if (fork_pid == 0) {
    std::signal(SIGTERM, on_sig);
    std::string p = out_dir + "/fork_child.json";
    while (!g_stop.load()) {
      write_status(p, "fork_child", self_exe);
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
    }
    _exit(0);
  }

  // 2) Test subprocess re-exec via /proc/self/exe with --type=renderer!
  pid_t exec_pid = fork();
  if (exec_pid == 0) {
    std::string dir_arg = "--out-dir=" + out_dir;
    char* child_argv[] = {
        const_cast<char*>(self_exe.c_str()),
        const_cast<char*>("--type=renderer"),
        const_cast<char*>(dir_arg.c_str()),
        nullptr,
    };
    execve(self_exe.c_str(), child_argv, environ);
    _exit(127);
  }

  std::string p = out_dir + "/parent.json";
  while (!g_stop.load()) {
    write_status(p, "parent", self_exe);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }

  bg_stop.store(true);
  bg.join();
  kill(fork_pid, SIGTERM);
  kill(exec_pid, SIGTERM);
  waitpid(fork_pid, nullptr, 0);
  waitpid(exec_pid, nullptr, 0);
  return 0;
}
""",
    )

    main_o = tc.compile_cxx_bitcode(sub / "mp_main.cc", sub / "mp_main.o")
    v1_o = tc.compile_cxx_bitcode(sub / "role_logic_v1.cc", sub / "role_logic_v1.o")
    v2_o = tc.compile_cxx_bitcode(sub / "role_logic_v2.cc", sub / "role_logic_v2.o")

    # Install self-discovering launcher: `app-vm` + `app-vm.llvmvm.manifest`!
    launcher = sub / "app-vm"
    shutil.copy2(bins.llvmvm, launcher)
    manifest = sub / "app-vm.llvmvm.manifest"
    tc.run_cmd([
        str(bins.llvmvm_index),
        "-o", str(manifest),
        "--base-dir", str(sub),
        str(main_o), str(v1_o),
        "-lstdc++", "-lpthread",
    ])

    sid, ctrl_dir, env = tc.make_session_env(sub, session_id="m3-multiproc")
    merged_env = os.environ.copy()
    merged_env.update(env)

    # Launch self-discovering launcher DIRECTLY (no `run <manifest>`!)
    proc = subprocess.Popen(
        [str(launcher), f"--out-dir={sub}"],
        env=merged_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        # Wait for all 3 processes (parent, fork_child, exec_child renderer) to register!
        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=3, expected_roles=["renderer"], timeout=20.0)
        print(f"Discovered {len(procs)} processes in session {sid}: {[(p['pid'], p.get('role')) for p in procs]}")

        st_parent = wait_json(sub / "parent.json", lambda s: s["banner"] == "MP_V1", "parent v1")
        st_fork = wait_json(sub / "fork_child.json", lambda s: s["banner"] == "MP_V1", "fork_child v1")
        st_exec = wait_json(sub / "exec_child.json", lambda s: s["banner"] == "MP_V1", "exec_child v1")

        # Verify self-discovering launcher /proc/self/exe path
        assert Path(st_parent["exe"]).resolve() == launcher.resolve()
        assert Path(st_exec["exe"]).resolve() == launcher.resolve()

        # Verify all 3 distinct PIDs appear in `llvmvm-ctl ps`
        ps_out = tc.run_cmd([str(bins.llvmvm_ctl), "ps", "--session", sid], env=env).stdout
        for label, st in [("parent", st_parent), ("fork_child", st_fork), ("exec_child", st_exec)]:
            assert str(st["pid"]) in ps_out, f"Missing {label} pid={st['pid']} in ps:\n{ps_out}"

        # 1) Hotswap ONLY `--role renderer` -> exec_child flips to MP_V2_SWAPPED while parent & fork_child STAY MP_V1!
        tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--role", "renderer", str(v2_o)],
            env=env,
        )
        wait_json(sub / "exec_child.json", lambda s: s["banner"] == "MP_V2_SWAPPED", "renderer v2")
        time.sleep(0.15)
        assert json.loads((sub / "parent.json").read_text())["banner"] == "MP_V1", "Parent mutated when targeting --role renderer!"
        assert json.loads((sub / "fork_child.json").read_text())["banner"] == "MP_V1", "Fork child mutated when targeting --role renderer!"

        # 2) Hotswap ONLY `fork_child` by PID (proving pthread_atfork created an independent ControlServer!)
        tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(st_fork["pid"]), str(v2_o)],
            env=env,
        )
        wait_json(sub / "fork_child.json", lambda s: s["banner"] == "MP_V2_SWAPPED", "fork_child v2")
        time.sleep(0.15)
        assert json.loads((sub / "parent.json").read_text())["banner"] == "MP_V1", "Parent mutated when targeting fork_child!"

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=15)
        assert proc.returncode == 0, f"Multiproc exited rc={proc.returncode}\nstderr={err}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_mp_"))
    try:
        test_virtual_exe(bins, tmp)
        test_fork_atfork_and_self_launcher(bins, tmp)
        print("PASS: m3_multiprocess_fork_launcher (virtual-exe, fork+pthread_atfork, /proc/self/exe launcher, --role targeting OK)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
