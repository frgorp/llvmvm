#!/usr/bin/env python3
"""M3 Regression: FR-011 parent launcher delegation, FR-007b --checkpoint-after-ctors, FR-010 --auto-grow-warmset, FR-012 direct parallel warmset boot."""

from __future__ import annotations

import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def ensure_newer_present(path: Path, ref_ns: int) -> None:
    while path.stat().st_mtime_ns <= ref_ns:
        time.sleep(0.01)
        os.utime(path, None)


def wait_for_socket(
    sock_path: Path, proc: subprocess.Popen | None = None, timeout: float = 30.0
) -> None:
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


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_ck_lnch_"))
    bg_procs: list[subprocess.Popen] = []
    try:
        def write_runtime(rt_val: int) -> None:
            tc.write_text(
                tmp / "runtime.cc",
                f"""#include <cstring>
extern "C" char g_ctor_log[512];
char g_ctor_log[512];
extern "C" int g_rt_ctor_runs;
int g_rt_ctor_runs = 0;
extern "C" int g_cow_counter;
int g_cow_counter = 100;

extern "C" void log_ctor(const char* tag) {{
  if (g_ctor_log[0] != '\\0') {{
    std::strncat(g_ctor_log, ",", sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
  }}
  std::strncat(g_ctor_log, tag, sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
}}

__attribute__((constructor)) static void ctor_runtime() {{
  ++g_rt_ctor_runs;
  log_ctor("runtime");
}}

extern "C" int runtime_val(int x) {{ return x + {rt_val}; }}
""",
            )

        def write_cold_growth(val: int) -> None:
            tc.write_text(
                tmp / "cold_growth.cc",
                f'extern "C" int cold_growth_fn(int x) {{ return x + {val}; }}\n',
            )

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
            tmp / "utility_mod.cc",
            'extern "C" int utility_work() { return 314; }\n',
        )
        write_runtime(100)
        write_cold_growth(700)

        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

extern "C" char g_ctor_log[512];
extern "C" int g_rt_ctor_runs;
extern "C" int g_cow_counter;
extern "C" int runtime_val(int x);
extern "C" int cold_growth_fn(int x);
extern "C" int utility_work();

static int run_child(char* exe, char* const argv[]) {
  pid_t p = fork();
  if (p < 0) return 126;
  if (p == 0) {
    execv(exe, argv);
    _exit(127);
  }
  int st = 0;
  if (waitpid(p, &st, 0) != p || !WIFEXITED(st)) return 125;
  return WEXITSTATUS(st);
}

int main(int argc, char** argv) {
  bool run_nested_launcher = false;
  bool spawn_utility = false;
  bool list_tests = false;
  bool recursive_probe = false;
  bool use_cold = false;
  std::string type_val;
  int delta = 5;

  for (int i = 1; i < argc; ++i) {
    std::string a(argv[i]);
    if (a == "--run-nested-launcher") run_nested_launcher = true;
    else if (a == "--spawn-utility") spawn_utility = true;
    else if (a == "--gtest_list_tests") list_tests = true;
    else if (a == "--recursive-probe") recursive_probe = true;
    else if (a == "--use-cold-growth") use_cold = true;
    else if (a.rfind("--type=", 0) == 0) type_val = a.substr(7);
    else if (a.rfind("--delta=", 0) == 0) delta = std::atoi(a.c_str() + 8);
  }

  const char* tz_sock = std::getenv("LLVMVM_TEST_ZYGOTE_SOCK");
  const char* sp_sock = std::getenv("LLVMVM_SUBPROC_ZYGOTE_SOCK");

  if (run_nested_launcher) {
    std::printf("LAUNCHER pid=%ld ppid=%ld tz_sock=%s sp_sock=%s\n",
                static_cast<long>(getpid()), static_cast<long>(getppid()),
                (tz_sock && *tz_sock) ? "SET" : "UNSET",
                (sp_sock && *sp_sock) ? "SET" : "UNSET");
    std::fflush(stdout);

    // 1. Spawn --gtest_list_tests child (must delegate & strip tz_sock).
    char* list_argv[] = {argv[0], const_cast<char*>("--gtest_list_tests"), nullptr};
    if (run_child(argv[0], list_argv) != 0) return 11;

    // 2. Spawn --single-process-tests worker which spawns --type=utility.
    char* work_argv[] = {
        argv[0],
        const_cast<char*>("--single-process-tests"),
        const_cast<char*>("--gtest_filter=AlphaSuite.*"),
        const_cast<char*>("--spawn-utility"),
        nullptr,
    };
    if (run_child(argv[0], work_argv) != 0) return 12;

    // 3. Spawn a nested launcher-style child to verify depth guard caps recursion at 1.
    char* rec_argv[] = {argv[0], const_cast<char*>("--recursive-probe"), nullptr};
    if (run_child(argv[0], rec_argv) != 0) return 13;
    return 0;
  }

  if (list_tests) {
    std::printf("LIST pid=%ld ppid=%ld tz_sock=%s\n",
                static_cast<long>(getpid()), static_cast<long>(getppid()),
                (tz_sock && *tz_sock) ? "SET" : "UNSET");
    return 0;
  }

  if (recursive_probe) {
    std::printf("RECPROBE pid=%ld ppid=%ld tz_sock=%s\n",
                static_cast<long>(getpid()), static_cast<long>(getppid()),
                (tz_sock && *tz_sock) ? "SET" : "UNSET");
    return 0;
  }

  if (type_val == "utility") {
    std::printf("UTILITY pid=%ld ppid=%ld tz_sock=%s uwork=%d\n",
                static_cast<long>(getpid()), static_cast<long>(getppid()),
                (tz_sock && *tz_sock) ? "SET" : "UNSET", utility_work());
    return 0;
  }

  if (spawn_utility) {
    std::printf("WORKER pid=%ld ppid=%ld tz_sock=%s sp_sock=%s ctors=%s\n",
                static_cast<long>(getpid()), static_cast<long>(getppid()),
                (tz_sock && *tz_sock) ? "SET" : "UNSET",
                (sp_sock && *sp_sock) ? "SET" : "UNSET", g_ctor_log);
    std::fflush(stdout);
    char* u_argv[] = {argv[0], const_cast<char*>("--type=utility"), nullptr};
    return run_child(argv[0], u_argv);
  }

  g_cow_counter += delta;
  int rtv = runtime_val(delta);
  int cgv = use_cold ? cold_growth_fn(delta) : -1;
  std::printf("RUN pid=%ld ppid=%ld rt_runs=%d rt_val=%d cow=%d ctors=%s cold=%d\n",
              static_cast<long>(getpid()), static_cast<long>(getppid()),
              g_rt_ctor_runs, rtv, g_cow_counter, g_ctor_log, cgv);
  return 0;
}
""",
        )

        obj_names = ["main", "runtime", "alpha_unittest", "beta_unittest", "utility_mod", "cold_growth"]
        objs = [tc.compile_cxx_bitcode(tmp / f"{n}.cc", tmp / f"{n}.o") for n in obj_names]

        launcher = tmp / "app-vm"
        shutil.copy2(bins.llvmvm, launcher)
        launcher.chmod(0o755)
        manifest = tmp / "app-vm.llvmvm.manifest"
        cache_dir = tmp / "objcache"

        tc.run_cmd(
            [
                str(bins.llvmvm_index),
                "-o",
                str(manifest),
                "--base-dir",
                str(tmp),
                *[str(o) for o in objs],
                "-lstdc++",
            ]
        )

        sid, ctrl_dir, base_sess_env = tc.make_session_env(tmp, session_id="ck-lnch")

        def make_env() -> dict[str, str]:
            env = dict(base_sess_env)
            env["LLVMVM_CACHE_DIR"] = str(cache_dir)
            for k in (
                "LLVMVM_TEST_ZYGOTE_SOCK",
                "LLVMVM_TEST_ZYGOTE",
                "LLVMVM_SUBPROC_ZYGOTE_SOCK",
                "LLVMVM_SUBPROC_ZYGOTE",
                "LLVMVM_RECORD_WARMSET",
                "LLVMVM_RECORD_WARMSET_DIR",
                "LLVMVM_PRELOAD_WARMSET",
                "LLVMVM_PRELOAD_WARMSET_DIR",
                "LLVMVM_VERBOSE",
            ):
                env.pop(k, None)
            return env

        # Record minimal baseline warmset (excludes cold_growth.o and *_unittest.o).
        warmset = tmp / "base.warmset"
        env_rec = make_env()
        env_rec["LLVMVM_RECORD_WARMSET"] = str(warmset)
        tc.run_cmd([str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*"], env=env_rec)
        ws_txt = warmset.read_text()
        assert "runtime.o" in ws_txt and "cold_growth.o" not in ws_txt, ws_txt

        # ------------------------------------------------------------------
        # Start ONE persistent zygote exercising FR-011 + FR-007b + FR-010!
        # ------------------------------------------------------------------
        sock = tmp / "zygote.sock"
        zproc = subprocess.Popen(
            [
                str(launcher),
                "zygote",
                "--manifest",
                str(manifest),
                "--socket",
                str(sock),
                "--warmset",
                str(warmset),
                "--virtual-exe",
                str(launcher),
                "--checkpoint-after-ctors",
                "--auto-grow-warmset",
                "--auto-grow-min-modules=1",
                "--hotswap-on-stale",
                "--control",
                "--share-subproc-zygote",
                "--verbose",
            ],
            env=make_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        bg_procs.append(zproc)
        wait_for_socket(sock, zproc)

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1, expected_roles=["zygote"])
        z_ctrl_sock = next(p["socket_path"] for p in procs if int(p["pid"]) == zproc.pid)
        assert len(list(Path(f"/proc/{zproc.pid}/task").iterdir())) == 1

        client_env = make_env()
        client_env["LLVMVM_TEST_ZYGOTE_SOCK"] = str(sock)

        # ------------------------------------------------------------------
        # 1. FR-011: Nested parent launcher -> list_tests -> worker -> utility
        #    ALL delegated to ONE zygote PID, with zero recursion!
        # ------------------------------------------------------------------
        res_nest = tc.run_cmd([str(launcher), "--run-nested-launcher"], env=client_env)
        by_tag: dict[str, dict[str, str]] = {}
        for ln in res_nest.stdout.splitlines():
            ln = ln.strip()
            if not ln:
                continue
            tag = ln.split()[0]
            by_tag[tag] = parse_kv(ln)

        assert set(by_tag.keys()) == {"LAUNCHER", "LIST", "WORKER", "UTILITY", "RECPROBE"}, res_nest.stdout
        assert int(by_tag["LAUNCHER"]["ppid"]) == zproc.pid, by_tag["LAUNCHER"]
        assert by_tag["LAUNCHER"]["tz_sock"] == "SET", by_tag["LAUNCHER"]
        assert by_tag["LAUNCHER"]["sp_sock"] == "SET", by_tag["LAUNCHER"]

        assert int(by_tag["LIST"]["ppid"]) == zproc.pid, by_tag["LIST"]
        assert by_tag["LIST"]["tz_sock"] == "UNSET", by_tag["LIST"]

        assert int(by_tag["WORKER"]["ppid"]) == zproc.pid, by_tag["WORKER"]
        assert by_tag["WORKER"]["tz_sock"] == "UNSET", by_tag["WORKER"]
        assert by_tag["WORKER"]["sp_sock"] == "SET", by_tag["WORKER"]

        assert int(by_tag["UTILITY"]["ppid"]) == zproc.pid, by_tag["UTILITY"]
        assert by_tag["UTILITY"]["tz_sock"] == "UNSET", by_tag["UTILITY"]
        assert by_tag["UTILITY"]["uwork"] == "314", by_tag["UTILITY"]

        # Depth guard must strip tz_sock on a level-1 non-worker child!
        assert int(by_tag["RECPROBE"]["ppid"]) == zproc.pid, by_tag["RECPROBE"]
        assert by_tag["RECPROBE"]["tz_sock"] == "UNSET", by_tag["RECPROBE"]
        print("1. FR-011 nested launcher -> list_tests -> worker -> utility + depth guard OK")

        # ------------------------------------------------------------------
        # 2. FR-007b: --checkpoint-after-ctors (runtime ctor runs ONCE in zygote,
        #    test ctors run per fork, hotswap of runtime ctor TU works!)
        # ------------------------------------------------------------------
        r_a1 = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--delta=5"],
                env=client_env,
            ).stdout
        )
        r_a2 = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--delta=9"],
                env=client_env,
            ).stdout
        )
        r_b = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=BetaSuite.*", "--delta=3"],
                env=client_env,
            ).stdout
        )
        r_all = parse_kv(
            tc.run_cmd([str(launcher), "--single-process-tests", "--delta=4"], env=client_env).stdout
        )

        assert int(r_a1["ppid"]) == zproc.pid and r_a1["rt_runs"] == "1" and r_a1["ctors"] == "runtime,alpha_ut", r_a1
        assert int(r_a2["ppid"]) == zproc.pid and r_a2["rt_runs"] == "1" and r_a2["cow"] == "109", r_a2
        assert int(r_b["ppid"]) == zproc.pid and r_b["rt_runs"] == "1" and r_b["ctors"] == "runtime,beta_ut", r_b
        assert int(r_all["ppid"]) == zproc.pid and r_all["rt_runs"] == "1", r_all
        assert set(r_all["ctors"].split(",")) == {"runtime", "alpha_ut", "beta_ut"}, r_all

        # Edit checkpointed runtime.cc -> auto-hotswaps cleanly on SAME zygote PID!
        rt_obj = tmp / "runtime.o"
        mt_rt = rt_obj.stat().st_mtime_ns
        write_runtime(250)
        tc.compile_cxx_bitcode(tmp / "runtime.cc", rt_obj)
        ensure_newer_present(rt_obj, mt_rt)

        r_rt_hs = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--delta=5"],
                env=client_env,
            ).stdout
        )
        assert int(r_rt_hs["ppid"]) == zproc.pid and r_rt_hs["rt_val"] == "255" and r_rt_hs["rt_runs"] == "1", r_rt_hs
        print("2. FR-007b --checkpoint-after-ctors + runtime TU hotswap OK")

        # ------------------------------------------------------------------
        # 3. FR-010: --auto-grow-warmset automatically absorbs cold_growth.o
        #    between forks and tracks it for subsequent auto-hotswap!
        # ------------------------------------------------------------------
        st_before = tc.send_jsonrpc(z_ctrl_sock, "status")["result"]
        mods_before = int(st_before["loaded_modules"])
        sym_before = tc.send_jsonrpc(z_ctrl_sock, "inspect", {"what": "symbol", "name": "cold_growth_fn"})
        assert not sym_before.get("result", {}).get("found", False), sym_before

        r_cg1 = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--use-cold-growth"],
                env=client_env,
            ).stdout
        )
        assert int(r_cg1["ppid"]) == zproc.pid and r_cg1["cold"] == "705", r_cg1

        # Wait briefly for parent zygote to reap worker & absorb delta warmset.
        deadline = time.monotonic() + 5.0
        grew = False
        while time.monotonic() < deadline:
            st_after = tc.send_jsonrpc(z_ctrl_sock, "status")["result"]
            if int(st_after["loaded_modules"]) > mods_before:
                grew = True
                break
            time.sleep(0.05)
        assert grew, f"expected zygote loaded_modules to grow beyond {mods_before}"
        assert len(list(Path(f"/proc/{zproc.pid}/task").iterdir())) == 1
        assert not list(Path("/tmp").glob(f"llvmvm-delta-{zproc.pid}-*.warmset")), "stray delta warmset file leaked"

        # Verify cold_growth_fn is now present directly inside the persistent zygote!
        sym_after = tc.send_jsonrpc(z_ctrl_sock, "inspect", {"what": "symbol", "name": "cold_growth_fn"})
        assert sym_after.get("result", {}).get("mangled_name") == "cold_growth_fn", sym_after

        # Edit cold_growth.cc -> recompile -> auto-hotswaps on SAME zygote PID (stamped by auto-grow!).
        cg_obj = tmp / "cold_growth.o"
        mt_cg = cg_obj.stat().st_mtime_ns
        write_cold_growth(850)
        tc.compile_cxx_bitcode(tmp / "cold_growth.cc", cg_obj)
        ensure_newer_present(cg_obj, mt_cg)
        r_cg2 = parse_kv(
            tc.run_cmd(
                [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--use-cold-growth"],
                env=client_env,
            ).stdout
        )
        assert int(r_cg2["ppid"]) == zproc.pid and r_cg2["cold"] == "855", r_cg2
        print("3. FR-010 --auto-grow-warmset convergence + auto-grown TU hotswap OK")

        # Clean shutdown of persistent zygote
        zproc.terminate()
        assert zproc.wait(timeout=5) == 0
        assert not sock.exists()

        # ------------------------------------------------------------------
        # 4. FR-007b Safety Gate: runtime ctor spawning a thread MUST be rejected!
        # ------------------------------------------------------------------
        bad_src = tc.write_text(
            tmp / "bad_thread_ctor.cc",
            r"""#include <thread>
#include <unistd.h>
__attribute__((constructor)) static void spawn_bg() {
  std::thread([]() { sleep(30); }).detach();
  usleep(20000);
}
int main() { return 0; }
""",
        )
        bad_o = tc.compile_cxx_bitcode(bad_src, tmp / "bad_thread_ctor.o")
        bad_manifest = tmp / "bad.llvmvm.manifest"
        tc.run_cmd(
            [
                str(bins.llvmvm_index),
                "-o",
                str(bad_manifest),
                "--base-dir",
                str(tmp),
                str(bad_o),
                "-lstdc++",
                "-lpthread",
            ]
        )
        bad_sock = tmp / "bad.sock"
        bad_res = tc.run_cmd(
            [
                str(bins.llvmvm),
                "zygote",
                "--manifest",
                str(bad_manifest),
                "--socket",
                str(bad_sock),
                "--checkpoint-after-ctors",
            ],
            env=make_env(),
            check=False,
        )
        assert bad_res.returncode == 2, (bad_res.returncode, bad_res.stderr)
        assert "active threads (must be 1)" in bad_res.stderr, bad_res.stderr
        assert not bad_sock.exists()
        print("4. FR-007b single-threaded safety gate rejected thread-spawning ctor OK")

        # ------------------------------------------------------------------
        # 5. FR-012: Direct parallel warmset preloading (auto-launcher & `llvmvm run`)
        # ------------------------------------------------------------------
        env_direct = make_env()
        env_direct["LLVMVM_TEST_ZYGOTE"] = "0"
        env_direct["LLVMVM_PRELOAD_WARMSET"] = str(warmset)
        env_direct["LLVMVM_VERBOSE"] = "1"
        r_dir_auto = tc.run_cmd([str(launcher), "--delta=7"], env=env_direct)
        kv_da = parse_kv(r_dir_auto.stdout)
        assert kv_da["rt_val"] == "257" and kv_da["rt_runs"] == "1", r_dir_auto.stdout
        assert "[llvmvm] direct preloaded warmset" in r_dir_auto.stderr, r_dir_auto.stderr

        # Subprocess role (--type=utility) must NOT preload browser warmset directly.
        r_dir_sub = tc.run_cmd([str(launcher), "--type=utility"], env=env_direct)
        assert "uwork=314" in r_dir_sub.stdout, r_dir_sub.stdout
        assert "[llvmvm] direct preloaded warmset" not in r_dir_sub.stderr, r_dir_sub.stderr

        # Standard CLI `llvmvm run --warmset <ws> --verbose <manifest>`
        r_dir_cli = tc.run_cmd(
            [str(bins.llvmvm), "run", "--warmset", str(warmset), "--verbose", str(manifest), "--", "--delta=8"],
            env=make_env(),
        )
        kv_dc = parse_kv(r_dir_cli.stdout)
        assert kv_dc["rt_val"] == "258", r_dir_cli.stdout
        assert "[llvmvm] direct preloaded warmset" in r_dir_cli.stderr, r_dir_cli.stderr
        print("5. FR-012 direct parallel warmset boot (launcher, subprocess skip, CLI run) OK")

        print("PASS: m3_checkpoint_and_launcher (FR-011 + FR-007b + FR-010 + FR-012 verified)")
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
