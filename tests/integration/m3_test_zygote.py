#!/usr/bin/env python3
"""M3 Regression: Pre-main() COW test zygote (warmset export/preload, fork-server, thin client, staleness, teardown)."""

from __future__ import annotations

import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def ensure_newer_present(path: Path, ref_ns: int) -> None:
    """Ensures `path` mtime is strictly newer than `ref_ns` without setting a future timestamp."""
    while path.stat().st_mtime_ns <= ref_ns:
        time.sleep(0.01)
        os.utime(path, None)


def wait_for_socket(sock_path: Path, proc: subprocess.Popen | None = None, timeout: float = 30.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc is not None and proc.poll() is not None:
            out, err = proc.communicate(timeout=2)
            raise AssertionError(
                f"zygote exited early (rc={proc.returncode}) before socket ready\n"
                f"stdout={out}\nstderr={err}"
            )
        if sock_path.exists():
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            try:
                s.connect(str(sock_path))
                return
            except OSError:
                pass
            finally:
                s.close()
        time.sleep(0.025)
    raise TimeoutError(f"timed out waiting for zygote socket {sock_path}")


def pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    try:
        stat_txt = Path(f"/proc/{pid}/stat").read_text()
        rp = stat_txt.rfind(")")
        if rp != -1 and stat_txt[rp + 2 : rp + 3] == "Z":
            return False
    except OSError:
        return False
    return True


def wait_pid_gone(pid: int, timeout: float = 5.0) -> bool:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not pid_alive(pid):
            return True
        time.sleep(0.03)
    return not pid_alive(pid)


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_tz_"))
    bg_procs: list[subprocess.Popen] = []
    try:
        # Build multi-TU split-LTO C++23 test binary with runtime + helper + two *_unittest TUs.
        tc.write_text(
            tmp / "runtime.cc",
            r"""#include <cstring>
extern "C" char g_ctor_log[512];
char g_ctor_log[512];
extern "C" int g_cow_counter;
int g_cow_counter = 100;

extern "C" void log_ctor(const char* tag) {
  if (g_ctor_log[0] != '\0') {
    std::strncat(g_ctor_log, ",", sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
  }
  std::strncat(g_ctor_log, tag, sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
}

__attribute__((constructor)) static void ctor_runtime() {
  log_ctor("runtime");
}
""",
        )

        def write_helper(base_val: int) -> None:
            tc.write_text(
                tmp / "helper.cc",
                f"""struct Adder {{
  virtual ~Adder() = default;
  virtual int add(int x) const {{ return x + {base_val}; }}
}};
struct DerivedAdder : Adder {{
  int add(int x) const override {{ return x + {base_val}; }}
}};
extern "C" int helper_compute(int x) {{
  DerivedAdder a;
  const Adder* p = &a;
  return p->add(x);
}}
""",
            )

        write_helper(200)

        tc.write_text(
            tmp / "alpha_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_alpha() { log_ctor("alpha_ut"); }
extern "C" void AlphaSuite_TestOne() {}
""",
        )
        tc.write_text(
            tmp / "beta_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_beta() { log_ctor("beta_ut"); }
extern "C" void BetaSuite_TestTwo() {}
""",
        )

        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern "C" char g_ctor_log[512];
extern "C" int g_cow_counter;
extern "C" int helper_compute(int x);

int main(int argc, char** argv) {
  int delta = 1;
  int spawn_n = 0;
  bool echo_io = false;
  bool do_abort = false;
  std::string hang_pidfile;

  for (int i = 1; i < argc; ++i) {
    std::string a(argv[i]);
    if (a.rfind("--delta=", 0) == 0) {
      delta = std::atoi(a.c_str() + 8);
    } else if (a.rfind("--spawn-children=", 0) == 0) {
      spawn_n = std::atoi(a.c_str() + 17);
    } else if (a == "--echo-io") {
      echo_io = true;
    } else if (a == "--abort") {
      do_abort = true;
    } else if (a.rfind("--hang-pidfile=", 0) == 0) {
      hang_pidfile = a.substr(15);
    }
  }

  if (spawn_n > 0) {
    const char* sock_env = std::getenv("LLVMVM_TEST_ZYGOTE_SOCK");
    std::printf("PARENT pid=%ld sock=%s\n", static_cast<long>(getpid()),
                (sock_env && *sock_env) ? sock_env : "UNSET");
    std::fflush(stdout);

    std::vector<pid_t> kids;
    for (int k = 1; k <= spawn_n; ++k) {
      pid_t p = fork();
      if (p == 0) {
        std::string d_arg = "--delta=" + std::to_string(k);
        char* cargv[] = {
            argv[0],
            const_cast<char*>("--single-process-tests"),
            const_cast<char*>("--gtest_filter=AlphaSuite.*"),
            const_cast<char*>(d_arg.c_str()),
            nullptr,
        };
        execv(argv[0], cargv);
        _exit(127);
      }
      kids.push_back(p);
    }
    int fail = 0;
    for (pid_t p : kids) {
      int st = 0;
      if (waitpid(p, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) fail = 1;
    }
    return fail;
  }

  if (do_abort) {
    std::abort();
  }

  if (!hang_pidfile.empty()) {
    pid_t gc = fork();
    if (gc == 0) {
      sleep(60);
      _exit(0);
    }
    if (FILE* f = std::fopen(hang_pidfile.c_str(), "w")) {
      std::fprintf(f, "%ld %ld\n", static_cast<long>(getpid()), static_cast<long>(gc));
      std::fclose(f);
    }
    sleep(60);
    return 0;
  }

  g_cow_counter += delta;
  usleep(40000);  // Overlap concurrent children to stress COW isolation.
  int hval = helper_compute(delta);
  const char* sock_env = std::getenv("LLVMVM_TEST_ZYGOTE_SOCK");
  const char* my_env = std::getenv("MY_TEST_VAR");

  if (echo_io) {
    char inbuf[256] = {};
    ssize_t nr = read(STDIN_FILENO, inbuf, sizeof(inbuf) - 1);
    if (nr > 0) {
      while (nr > 0 && (inbuf[nr - 1] == '\n' || inbuf[nr - 1] == '\r')) --nr;
      inbuf[nr] = '\0';
    }
    char cwdbuf[512] = {};
    if (!getcwd(cwdbuf, sizeof(cwdbuf))) std::strcpy(cwdbuf, "ERR");
    std::fprintf(stderr, "ERR_TAG=%s\n", my_env ? my_env : "NONE");
    std::fflush(stderr);
    std::printf(
        "CHILD pid=%ld ppid=%ld ctors=%s cow=%d helper=%d sock=%s env=%s cwd=%s stdin=%s\n",
        static_cast<long>(getpid()), static_cast<long>(getppid()), g_ctor_log,
        g_cow_counter, hval, (sock_env && *sock_env) ? sock_env : "UNSET",
        my_env ? my_env : "NONE", cwdbuf, inbuf);
    return 0;
  }

  std::printf("CHILD pid=%ld ppid=%ld ctors=%s cow=%d helper=%d sock=%s\n",
              static_cast<long>(getpid()), static_cast<long>(getppid()), g_ctor_log,
              g_cow_counter, hval, (sock_env && *sock_env) ? sock_env : "UNSET");
  return 0;
}
""",
        )

        obj_names = ["main", "runtime", "helper", "alpha_unittest", "beta_unittest"]
        objs = [tc.compile_cxx_bitcode(tmp / f"{n}.cc", tmp / f"{n}.o") for n in obj_names]

        # Install auto-discovering launcher + manifest side by side.
        launcher = tmp / "testapp-vm"
        shutil.copy2(bins.llvmvm, launcher)
        launcher.chmod(0o755)
        manifest = tmp / "testapp-vm.llvmvm.manifest"
        cache_dir = tmp / "objcache"

        def build_manifest() -> None:
            tc.run_cmd([
                str(bins.llvmvm_index),
                "-o", str(manifest),
                "--base-dir", str(tmp),
                *[str(o) for o in objs],
                "-lstdc++",
            ])

        build_manifest()

        def base_env(sess: str) -> dict[str, str]:
            _, _, env = tc.make_session_env(tmp, session_id=sess)
            env["LLVMVM_CACHE_DIR"] = str(cache_dir)
            env.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
            env.pop("LLVMVM_TEST_ZYGOTE", None)
            env.pop("LLVMVM_RECORD_WARMSET", None)
            env.pop("LLVMVM_WARMSET_PATH", None)
            return env

        # ------------------------------------------------------------------
        # 1. Warmset recording via LLVMVM_RECORD_WARMSET & test-file exclusion
        # ------------------------------------------------------------------
        warmset = tmp / "testapp-vm.llvmvm.manifest.warmset"
        env_rec = base_env("rec")
        env_rec["LLVMVM_RECORD_WARMSET"] = str(warmset)
        res_rec = tc.run_cmd([str(launcher), "--single-process-tests", "--delta=2"], env=env_rec)
        kv_rec = parse_kv(res_rec.stdout)
        assert kv_rec["cow"] == "102" and kv_rec["helper"] == "202", res_rec.stdout
        assert warmset.is_file(), "warmset file not created"
        ws_lines = [ln.strip() for ln in warmset.read_text().splitlines() if ln.strip()]
        assert ws_lines[0] == "LLVMWS01", ws_lines[:5]
        m_lines = [ln[2:] for ln in ws_lines if ln.startswith("M ")]
        s_lines = [ln[2:] for ln in ws_lines if ln.startswith("S ")]
        assert any("runtime.o" in m for m in m_lines), m_lines
        assert any("helper.o" in m for m in m_lines), m_lines
        assert not any("_unittest.o" in m for m in m_lines), f"test-registration module leaked into warmset: {m_lines}"
        assert "helper_compute" in s_lines, s_lines
        assert not list(tmp.glob("*.warmset.tmp.*")), "stray warmset temp file left behind"
        print(f"1. Warmset recording OK ({len(m_lines)} modules, {len(s_lines)} symbols, *_unittest.o excluded)")

        # ------------------------------------------------------------------
        # 2. Auto-zygote launcher mode: parallel children, COW isolation, ctor pruning, cleanup
        # ------------------------------------------------------------------
        env_auto = base_env("auto")
        env_auto["LLVMVM_WARMSET_PATH"] = str(warmset)
        res_auto = tc.run_cmd(
            [str(launcher), "--gtest_filter=AlphaSuite.*", "--spawn-children=3"],
            env=env_auto,
        )
        lines_auto = [ln.strip() for ln in res_auto.stdout.splitlines() if ln.strip()]
        parent_lines = [ln for ln in lines_auto if ln.startswith("PARENT ")]
        child_lines = [ln for ln in lines_auto if ln.startswith("CHILD ")]
        assert len(parent_lines) == 1 and len(child_lines) == 3, lines_auto
        pkv = parse_kv(parent_lines[0])
        parent_pid = int(pkv["pid"])
        auto_sock = Path(pkv["sock"])
        assert str(auto_sock) == f"/tmp/llvmvm-tz-{parent_pid}.sock", pkv

        child_kvs = [parse_kv(ln) for ln in child_lines]
        ppids = {int(kv["ppid"]) for kv in child_kvs}
        assert len(ppids) == 1, f"expected all 3 children to share 1 zygote ppid, got {ppids}"
        auto_zygote_pid = next(iter(ppids))
        assert auto_zygote_pid != parent_pid, "children ran under parent instead of auto-spawned zygote!"
        assert sorted(int(kv["cow"]) for kv in child_kvs) == [101, 102, 103], child_kvs
        assert sorted(int(kv["helper"]) for kv in child_kvs) == [201, 202, 203], child_kvs
        for kv in child_kvs:
            assert kv["sock"] == "UNSET", kv
            ctors = set(kv["ctors"].split(","))
            assert ctors == {"runtime", "alpha_ut"}, f"expected AlphaSuite prune, got {ctors}"
        assert wait_pid_gone(auto_zygote_pid, timeout=5.0), f"auto-zygote {auto_zygote_pid} lingered after parent exit"
        assert not auto_sock.exists(), f"auto-zygote socket {auto_sock} was not unlinked"
        print(f"2. Auto-zygote mode OK (zygote_pid={auto_zygote_pid}, 3 parallel COW children, reaped & unlinked)")

        # ------------------------------------------------------------------
        # 3. Direct `llvmvm zygote`: I/O, cwd, env, closed FD 0, SIGABRT, SIGKILL teardown, opt-out, .o stale
        # ------------------------------------------------------------------
        sock3 = tmp / "z3.sock"
        env_z3 = base_env("z3")
        z3 = subprocess.Popen(
            [
                str(launcher), "zygote",
                "--manifest", str(manifest),
                "--socket", str(sock3),
                "--warmset", str(warmset),
                "--virtual-exe", str(launcher),
                "--exit-on-stale",
            ],
            env=env_z3,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        bg_procs.append(z3)
        wait_for_socket(sock3, z3)

        # 3a. stdin/stdout/stderr/cwd/env + BetaSuite ctor pruning
        sub_cwd = tmp / "custom_cwd"
        sub_cwd.mkdir()
        env_3a = base_env("3a")
        env_3a["LLVMVM_TEST_ZYGOTE_SOCK"] = str(sock3)
        env_3a["MY_TEST_VAR"] = "zy_payload_42"
        r3a = subprocess.run(
            [str(launcher), "--single-process-tests", "--gtest_filter=BetaSuite.*", "--echo-io", "--delta=5"],
            input="hello-zygote\n",
            cwd=sub_cwd,
            env=env_3a,
            text=True,
            capture_output=True,
            check=True,
        )
        kv3a = parse_kv(r3a.stdout)
        assert int(kv3a["ppid"]) == z3.pid, kv3a
        assert kv3a["stdin"] == "hello-zygote", kv3a
        assert kv3a["cwd"] == str(sub_cwd), kv3a
        assert kv3a["env"] == "zy_payload_42", kv3a
        assert kv3a["sock"] == "UNSET", kv3a
        assert kv3a["cow"] == "105" and kv3a["helper"] == "205", kv3a
        assert set(kv3a["ctors"].split(",")) == {"runtime", "beta_ut"}, kv3a
        assert "ERR_TAG=zy_payload_42" in r3a.stderr, r3a.stderr

        # 3b. Closed FD 0 (/dev/null substitution)
        r3b = subprocess.run(
            [
                sys.executable, "-c",
                "import os, subprocess, sys; os.close(0); "
                "sys.exit(subprocess.call(sys.argv[1:]))",
                str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--echo-io", "--delta=6",
            ],
            cwd=sub_cwd,
            env=env_3a,
            text=True,
            capture_output=True,
            check=True,
        )
        kv3b = parse_kv(r3b.stdout)
        assert int(kv3b["ppid"]) == z3.pid and kv3b["stdin"] == "" and kv3b["cow"] == "106", kv3b

        # 3c. Signal propagation (SIGABRT -> -6)
        r3c = subprocess.run(
            [str(launcher), "--single-process-tests", "--abort"],
            env=env_3a,
            text=True,
            capture_output=True,
        )
        assert r3c.returncode == -signal.SIGABRT, f"expected -SIGABRT (-6), got {r3c.returncode}"

        # 3d. Client SIGKILL tears down worker + grandchild process group
        hang_pf = tmp / "hang_pids.txt"
        client_hang = subprocess.Popen(
            [str(launcher), "--single-process-tests", f"--hang-pidfile={hang_pf}"],
            env=env_3a,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        bg_procs.append(client_hang)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline and (not hang_pf.exists() or not hang_pf.read_text().strip()):
            time.sleep(0.02)
        assert hang_pf.exists() and hang_pf.read_text().strip(), "hanging worker failed to write pidfile"
        w_pid, gc_pid = (int(x) for x in hang_pf.read_text().strip().split())
        assert pid_alive(w_pid) and pid_alive(gc_pid)
        client_hang.kill()
        client_hang.wait(timeout=5)
        assert wait_pid_gone(w_pid, timeout=5.0), f"worker {w_pid} survived client SIGKILL!"
        assert wait_pid_gone(gc_pid, timeout=5.0), f"grandchild {gc_pid} survived client SIGKILL!"

        # 3e. LLVMVM_TEST_ZYGOTE=0 opt-out bypasses live zygote
        env_3e = dict(env_3a)
        env_3e["LLVMVM_TEST_ZYGOTE"] = "0"
        r3e = tc.run_cmd([str(launcher), "--single-process-tests", "--delta=7"], env=env_3e)
        kv3e = parse_kv(r3e.stdout)
        assert int(kv3e["ppid"]) != z3.pid and kv3e["cow"] == "107", kv3e

        # 3f. .o mtime staleness -> fallback to local execution (picking up updated helper) + --exit-on-stale
        time.sleep(0.30)  # Past 250 ms staleness-check debounce window.
        mt_helper = (tmp / "helper.o").stat().st_mtime_ns
        write_helper(500)
        tc.compile_cxx_bitcode(tmp / "helper.cc", tmp / "helper.o")
        ensure_newer_present(tmp / "helper.o", mt_helper)

        r3f = tc.run_cmd([str(launcher), "--single-process-tests", "--delta=1"], env=env_3a)
        kv3f = parse_kv(r3f.stdout)
        assert int(kv3f["ppid"]) != z3.pid, f"expected local fallback on stale .o, got {kv3f}"
        assert kv3f["helper"] == "501", f"expected updated helper=501 on local fallback, got {kv3f}"
        z3_rc = z3.wait(timeout=5)
        assert z3_rc == 0, f"expected --exit-on-stale zygote rc=0, got {z3_rc}"
        assert not sock3.exists(), "stale zygote did not unlink socket"
        print("3. Direct zygote OK (3a I/O+prune, 3b closed-fd0, 3c SIGABRT, 3d SIGKILL pgrp, 3e opt-out, 3f .o stale)")

        # ------------------------------------------------------------------
        # 4. Manifest mtime staleness fallback + --exit-on-stale
        # ------------------------------------------------------------------
        sock4 = tmp / "z4.sock"
        z4 = subprocess.Popen(
            [
                str(launcher), "zygote",
                "--manifest", str(manifest),
                "--socket", str(sock4),
                "--warmset", str(warmset),
                "--virtual-exe", str(launcher),
                "--exit-on-stale",
            ],
            env=base_env("z4"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        bg_procs.append(z4)
        wait_for_socket(sock4, z4)
        env_4 = base_env("c4")
        env_4["LLVMVM_TEST_ZYGOTE_SOCK"] = str(sock4)
        kv4_ok = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests", "--delta=3"], env=env_4).stdout)
        assert int(kv4_ok["ppid"]) == z4.pid and kv4_ok["helper"] == "503", kv4_ok

        time.sleep(0.30)  # Past 250 ms debounce window.
        mt_man = manifest.stat().st_mtime_ns
        build_manifest()
        ensure_newer_present(manifest, mt_man)
        kv4_stale = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests", "--delta=4"], env=env_4).stdout)
        assert int(kv4_stale["ppid"]) != z4.pid and kv4_stale["helper"] == "504", kv4_stale
        assert z4.wait(timeout=5) == 0
        assert not sock4.exists()
        print("4. Manifest mtime staleness + --exit-on-stale OK")

        # ------------------------------------------------------------------
        # 5. --idle-timeout clean exit & socket unlink
        # ------------------------------------------------------------------
        sock5 = tmp / "z5.sock"
        t_idle = time.monotonic()
        z5 = subprocess.Popen(
            [
                str(launcher), "zygote",
                "--manifest", str(manifest),
                "--socket", str(sock5),
                "--warmset", str(warmset),
                "--idle-timeout", "1",
            ],
            env=base_env("z5"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        bg_procs.append(z5)
        wait_for_socket(sock5, z5)
        z5_rc = z5.wait(timeout=6)
        elapsed_idle = time.monotonic() - t_idle
        assert z5_rc == 0, f"expected --idle-timeout rc=0, got {z5_rc}"
        assert not sock5.exists(), "idle-timeout zygote did not unlink socket"
        print(f"5. --idle-timeout OK (exited cleanly in {elapsed_idle:.2f}s)")

        # ------------------------------------------------------------------
        # 6. --parent-pid PR_SET_PDEATHSIG cleanup on parent SIGKILL
        # ------------------------------------------------------------------
        sock6 = tmp / "z6.sock"
        zpid_file = tmp / "z6_pid.txt"
        mid = subprocess.Popen(
            [
                sys.executable, "-c",
                "import os, pathlib, subprocess, sys, time; "
                "p = subprocess.Popen([sys.argv[1], 'zygote', '--manifest', sys.argv[2], "
                "'--socket', sys.argv[3], '--warmset', sys.argv[4], "
                "'--parent-pid', str(os.getpid())]); "
                "pathlib.Path(sys.argv[5]).write_text(str(p.pid)); "
                "time.sleep(60)",
                str(launcher), str(manifest), str(sock6), str(warmset), str(zpid_file),
            ],
            env=base_env("z6"),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        bg_procs.append(mid)
        wait_for_socket(sock6, mid)
        z6_pid = int(zpid_file.read_text().strip())
        assert pid_alive(z6_pid)
        mid.kill()
        mid.wait(timeout=5)
        assert wait_pid_gone(z6_pid, timeout=5.0), f"zygote {z6_pid} survived parent SIGKILL!"
        assert not sock6.exists(), "PDEATHSIG zygote did not unlink socket"
        print(f"6. --parent-pid PR_SET_PDEATHSIG cleanup OK (zygote {z6_pid} exited & unlinked)")

        print("PASS: m3_test_zygote (all 6 pre-main COW test zygote suites verified)")
        return 0
    finally:
        for p in bg_procs:
            if p.poll() is None:
                try:
                    p.kill()
                    p.wait(timeout=2)
                except Exception:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
