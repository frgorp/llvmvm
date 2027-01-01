#!/usr/bin/env python3
"""M3 Regression: Persistent auto-hotswapping test zygote (--hotswap-on-stale --control)."""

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
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_zygote_hs_"))
    zproc: subprocess.Popen | None = None
    try:
        # Multi-TU split-LTO C++23 test binary: runtime + preloaded helper + non-preloaded *_unittest + main.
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

        def write_helper(
            add_offset: int,
            *,
            add_new_ctor: bool = False,
            crash_segv: bool = False,
            break_abi: bool = False,
        ) -> None:
            if break_abi:
                struct_def = """struct HelperState {
  int32_t bias;
  int64_t injected_break;
  int32_t scale;
};
HelperState g_helper_state = {200, 99, 1};
"""
            else:
                struct_def = """struct HelperState {
  int32_t bias;
  int32_t scale;
};
HelperState g_helper_state = {200, 1};
"""

            if add_new_ctor:
                ctor_block = """extern "C" void log_ctor(const char* tag);
int g_helper_new_ctor_runs = 0;
__attribute__((constructor)) static void ctor_helper_new() {
  ++g_helper_new_ctor_runs;
  log_ctor("helper_new");
}
"""
                ctor_term = " + g_helper_new_ctor_runs * 1000"
            else:
                ctor_block = ""
                ctor_term = ""

            if crash_segv:
                body = f"""  DerivedAdder a;
  const Adder* p = &a;
  volatile int* null_ptr = nullptr;
  return *null_ptr + p->add(x){ctor_term};"""
            else:
                body = f"""  DerivedAdder a;
  const Adder* p = &a;
  return p->add(x) + {add_offset}{ctor_term};"""

            tc.write_text(
                tmp / "helper.cc",
                f"""#include <cstdint>
{struct_def}
{ctor_block}
struct Adder {{
  virtual ~Adder() = default;
  virtual int add(int x) const {{ return x * g_helper_state.scale + g_helper_state.bias; }}
}};
struct DerivedAdder : Adder {{
  int add(int x) const override {{ return x * g_helper_state.scale + g_helper_state.bias; }}
}};
extern "C" int helper_compute(int x) {{
{body}
}}
""",
            )

        def write_alpha_unittest(val: int) -> None:
            tc.write_text(
                tmp / "alpha_unittest.cc",
                f"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_alpha() {{ log_ctor("alpha_ut"); }}
extern "C" int alpha_test_val() {{ return {val}; }}
extern "C" void AlphaSuite_TestOne() {{}}
""",
            )

        write_helper(0)
        write_alpha_unittest(11)

        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

extern "C" char g_ctor_log[512];
extern "C" int g_cow_counter;
extern "C" int helper_compute(int x);
extern "C" int alpha_test_val();

int main(int argc, char** argv) {
  int delta = 1;
  for (int i = 1; i < argc; ++i) {
    std::string a(argv[i]);
    if (a.rfind("--delta=", 0) == 0) {
      delta = std::atoi(a.c_str() + 8);
    }
  }
  g_cow_counter += delta;
  int hval = helper_compute(delta);
  int aval = alpha_test_val();
  std::printf("CHILD pid=%ld ppid=%ld ctors=%s cow=%d helper=%d alpha=%d\n",
              static_cast<long>(getpid()), static_cast<long>(getppid()),
              g_ctor_log, g_cow_counter, hval, aval);
  return 0;
}
""",
        )

        obj_names = ["main", "runtime", "helper", "alpha_unittest"]
        objs = [tc.compile_cxx_bitcode(tmp / f"{n}.cc", tmp / f"{n}.o") for n in obj_names]

        launcher = tmp / "testapp-vm"
        shutil.copy2(bins.llvmvm, launcher)
        launcher.chmod(0o755)
        manifest = tmp / "testapp-vm.llvmvm.manifest"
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

        sid, ctrl_dir, base_sess_env = tc.make_session_env(tmp, session_id="zygote-hs")
        control_base = ctrl_dir / "llvmvm"

        def make_env() -> dict[str, str]:
            env = dict(base_sess_env)
            env["LLVMVM_CACHE_DIR"] = str(cache_dir)
            env.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
            env.pop("LLVMVM_TEST_ZYGOTE", None)
            env.pop("LLVMVM_RECORD_WARMSET", None)
            env.pop("LLVMVM_WARMSET_PATH", None)
            return env

        # Record warmset so helper.o + runtime.o + main.o are preloaded and alpha_unittest.o is not.
        warmset = tmp / "testapp-vm.llvmvm.manifest.warmset"
        env_rec = make_env()
        env_rec["LLVMVM_RECORD_WARMSET"] = str(warmset)
        rec_res = tc.run_cmd(
            [str(launcher), "--single-process-tests", "--gtest_filter=AlphaSuite.*", "--delta=2"],
            env=env_rec,
        )
        kv_rec = parse_kv(rec_res.stdout)
        assert kv_rec["helper"] == "202" and kv_rec["alpha"] == "11", rec_res.stdout
        ws_text = warmset.read_text()
        assert "helper.o" in ws_text and "alpha_unittest.o" not in ws_text, ws_text

        # Start persistent auto-hotswapping zygote with passive ControlServer.
        sock = tmp / "persistent.sock"
        z_env = make_env()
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
                "--hotswap-on-stale",
                "--control",
                "--verbose",
            ],
            env=z_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_for_socket(sock, zproc)

        # Verify passive ControlServer registers zygote descriptor (single-threaded, zero bg threads).
        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1, expected_roles=["zygote"])
        z_descs = [p for p in procs if int(p["pid"]) == zproc.pid]
        assert len(z_descs) == 1, f"expected zygote pid={zproc.pid} in control registry, got {procs}"
        z_ctrl_sock = Path(z_descs[0]["socket_path"])
        z_ctrl_desc = Path(z_descs[0]["_desc_path"])

        ps_out = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "ps",
                "--session",
                sid,
                "--control-dir",
                str(control_base),
                "--json",
            ],
            env=z_env,
        )
        ps_data = tc.parse_json_from_output(ps_out.stdout)
        assert isinstance(ps_data, list) and any(
            int(p["pid"]) == zproc.pid and p["role"] == "zygote" for p in ps_data
        ), ps_out.stdout

        # Verify zygote stays strictly single-threaded before serving requests.
        thread_count = len(list(Path(f"/proc/{zproc.pid}/task").iterdir()))
        assert thread_count == 1, f"persistent zygote must stay single-threaded, found {thread_count}"

        client_env = make_env()
        client_env["LLVMVM_TEST_ZYGOTE_SOCK"] = str(sock)

        def run_test(delta: int = 5, *, check: bool = True) -> subprocess.CompletedProcess:
            return tc.run_cmd(
                [
                    str(launcher),
                    "--single-process-tests",
                    "--gtest_filter=AlphaSuite.*",
                    f"--delta={delta}",
                ],
                env=client_env,
                check=check,
            )

        # ------------------------------------------------------------------
        # 1. Baseline invocation served by persistent zygote
        # ------------------------------------------------------------------
        r1 = run_test(5)
        kv1 = parse_kv(r1.stdout)
        assert int(kv1["ppid"]) == zproc.pid, kv1
        assert kv1["helper"] == "205" and kv1["alpha"] == "11" and kv1["cow"] == "105", kv1
        assert kv1["ctors"] == "runtime,alpha_ut", kv1
        print(f"1. Baseline persistent zygote OK (pid={zproc.pid}, helper=205)")

        # ------------------------------------------------------------------
        # 2. Edit helper.cc (+ brand-new static ctor) -> recompile helper.o ->
        #    auto-hotswaps in-place with NO zygote restart & deferred ctor replay post-fork!
        # ------------------------------------------------------------------
        helper_obj = tmp / "helper.o"
        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(300, add_new_ctor=True)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        # Run twice back-to-back to verify:
        # (a) same zygote PID (no restart),
        # (b) updated helper + deferred new ctor ran post-fork (200 + 300 + 1000 + delta),
        # (c) deferred ctor did NOT mutate pre-fork COW state (runs exactly once per child!).
        r2a = run_test(5)
        kv2a = parse_kv(r2a.stdout)
        assert int(kv2a["ppid"]) == zproc.pid, f"expected in-place auto-hotswap, got {kv2a}"
        assert kv2a["helper"] == "1505" and kv2a["cow"] == "105", kv2a
        assert kv2a["ctors"] == "runtime,alpha_ut,helper_new", kv2a

        r2b = run_test(7)
        kv2b = parse_kv(r2b.stdout)
        assert int(kv2b["ppid"]) == zproc.pid, kv2b
        assert kv2b["helper"] == "1507" and kv2b["cow"] == "107", kv2b
        assert kv2b["ctors"] == "runtime,alpha_ut,helper_new", kv2b

        # Edit non-preloaded *_unittest.o -> picked up lazily on the same zygote PID.
        ut_obj = tmp / "alpha_unittest.o"
        mt_ut = ut_obj.stat().st_mtime_ns
        write_alpha_unittest(22)
        tc.compile_cxx_bitcode(tmp / "alpha_unittest.cc", ut_obj)
        ensure_newer_present(ut_obj, mt_ut)
        r2c = run_test(5)
        kv2c = parse_kv(r2c.stdout)
        assert int(kv2c["ppid"]) == zproc.pid and kv2c["alpha"] == "22" and kv2c["helper"] == "1505", kv2c
        print("2. Auto-hotswap in-place + deferred post-fork ctor + lazy unittest reload OK")

        # ------------------------------------------------------------------
        # 3. Explicit `llvmvm-ctl swap` and `llvmvm-ctl rollback` against running zygote PID
        # ------------------------------------------------------------------
        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(700, add_new_ctor=True)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        swap_proc = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "swap",
                "--pid",
                str(zproc.pid),
                "--control-dir",
                str(control_base),
                "--json",
                str(helper_obj),
            ],
            env=z_env,
        )
        swap_json = tc.parse_json_from_output(swap_proc.stdout)
        assert isinstance(swap_json, list) and len(swap_json) == 1, swap_proc.stdout
        swap_res = swap_json[0]
        assert swap_res.get("ok") is True, swap_json
        swapped_mods = swap_res.get("swapped_modules", [])
        assert swapped_mods, swap_json
        helper_mod_id = swapped_mods[0]

        r3_swap = run_test(5)
        kv3_swap = parse_kv(r3_swap.stdout)
        assert int(kv3_swap["ppid"]) == zproc.pid and kv3_swap["helper"] == "1905", kv3_swap

        rb_proc = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "rollback",
                "--pid",
                str(zproc.pid),
                "--control-dir",
                str(control_base),
                "--json",
                helper_mod_id,
            ],
            env=z_env,
        )
        rb_json = tc.parse_json_from_output(rb_proc.stdout)
        assert isinstance(rb_json, list) and len(rb_json) == 1, rb_proc.stdout
        rb_res = rb_json[0]
        assert rb_res.get("ok") is True, rb_json

        # Next fork must see rolled-back code (1505), NOT get re-swapped back to 1905!
        r3_rb = run_test(5)
        kv3_rb = parse_kv(r3_rb.stdout)
        assert int(kv3_rb["ppid"]) == zproc.pid, kv3_rb
        assert kv3_rb["helper"] == "1505", f"expected rolled-back helper=1505, got {kv3_rb}"
        print(f"3. Explicit `llvmvm-ctl swap` + `rollback` OK (mod={helper_mod_id})")

        # ------------------------------------------------------------------
        # 4. Child crash (SIGSEGV) does NOT harm persistent zygote; next fix succeeds
        # ------------------------------------------------------------------
        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(0, add_new_ctor=True, crash_segv=True)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        r4_crash = run_test(5, check=False)
        assert r4_crash.returncode == -signal.SIGSEGV, (
            f"expected -SIGSEGV (-11), got {r4_crash.returncode}\n"
            f"stdout={r4_crash.stdout}\nstderr={r4_crash.stderr}"
        )
        assert zproc.poll() is None, "persistent zygote died when forked child hit SIGSEGV!"

        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(400, add_new_ctor=True)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        r4_fixed = run_test(5)
        kv4_fixed = parse_kv(r4_fixed.stdout)
        assert int(kv4_fixed["ppid"]) == zproc.pid and kv4_fixed["helper"] == "1605", kv4_fixed
        print("4. Child SIGSEGV isolation + recovery on persistent zygote OK")

        # ------------------------------------------------------------------
        # 5. ABI-breaking struct-size change -> rejected cleanly (kStatusStale ->
        #    local fallback), rejection cache avoids thrashing, fixing ABI resumes zygote!
        # ------------------------------------------------------------------
        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(800, add_new_ctor=False, break_abi=True)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        # First run: zygote rejects ABI break -> kStatusStale -> client falls back locally.
        r5_abi1 = run_test(5)
        kv5_abi1 = parse_kv(r5_abi1.stdout)
        assert int(kv5_abi1["ppid"]) != zproc.pid, f"expected local fallback on ABI break, got {kv5_abi1}"
        assert kv5_abi1["helper"] == "1005", kv5_abi1
        assert zproc.poll() is None, "persistent zygote exited on recoverable ABI rejection!"

        # Second run without editing: rejection cache returns kStatusStale immediately.
        r5_abi2 = run_test(6)
        kv5_abi2 = parse_kv(r5_abi2.stdout)
        assert int(kv5_abi2["ppid"]) != zproc.pid and kv5_abi2["helper"] == "1006", kv5_abi2
        assert zproc.poll() is None

        # Fix ABI back to original struct layout with a new compatible value -> zygote resumes!
        mt_prev = helper_obj.stat().st_mtime_ns
        write_helper(950, add_new_ctor=True, break_abi=False)
        tc.compile_cxx_bitcode(tmp / "helper.cc", helper_obj)
        ensure_newer_present(helper_obj, mt_prev)

        r5_ok = run_test(5)
        kv5_ok = parse_kv(r5_ok.stdout)
        assert int(kv5_ok["ppid"]) == zproc.pid, f"expected zygote to resume after ABI fix, got {kv5_ok}"
        assert kv5_ok["helper"] == "2155", kv5_ok
        print("5. ABI rejection fallback + rejection cache + recovery OK")

        # ------------------------------------------------------------------
        # 6. Clean SIGTERM shutdown & socket/descriptor cleanup
        # ------------------------------------------------------------------
        zproc.terminate()
        z_rc = zproc.wait(timeout=5)
        assert z_rc == 0, f"expected clean zygote exit rc=0, got {z_rc}"
        assert not sock.exists(), "zygote socket was not unlinked on exit"
        assert not z_ctrl_sock.exists(), "passive control socket was not unlinked on exit"
        assert not z_ctrl_desc.exists(), "passive control descriptor was not removed on exit"
        print("6. Clean shutdown & control socket cleanup OK")

        print("PASS: m3_zygote_hotswap (all 6 persistent auto-hotswap zygote suites verified)")
        return 0
    finally:
        if zproc is not None and zproc.poll() is None:
            try:
                zproc.kill()
                zproc.wait(timeout=2)
            except Exception:
                pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
