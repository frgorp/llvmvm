#!/usr/bin/env python3
"""M2 Exit Gate: Atomic multi-module swap, O(1) multi-generation rollback, and live Tier 1 <-> Tier 0 switching."""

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


def wait_state(path: Path, pred, desc: str, timeout: float = 15.0) -> dict:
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
        time.sleep(0.04)
    raise TimeoutError(f"Timed out waiting for {desc}; last={last}")


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_multi_tier_"))
    proc = None
    try:
        # Two cooperating modules maintaining invariant: mod_a_val() + mod_b_val() == 100
        tc.write_text(tmp / "mod_a_v1.cc", 'extern "C" int mod_a_val() { return 30; }\n')
        tc.write_text(tmp / "mod_b_v1.cc", 'extern "C" int mod_b_val() { return 70; }\n')

        tc.write_text(tmp / "mod_a_v2.cc", 'extern "C" int mod_a_val() { return 85; }\n')
        tc.write_text(tmp / "mod_b_v2.cc", 'extern "C" int mod_b_val() { return 15; }\n')

        tc.write_text(tmp / "mod_a_v3.cc", 'extern "C" int mod_a_val() { return 42; }\n')
        # Broken mod_b with signature break to verify atomic all-or-nothing rejection!
        tc.write_text(tmp / "mod_b_bad.cc", 'extern "C" int mod_b_val(int extra) { return 58 + extra; }\n')

        tc.write_text(
            tmp / "main.cc",
            r"""
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

extern "C" int mod_a_val();
extern "C" int mod_b_val();

extern "C" __attribute__((noinline)) int tier_target_compute(int x) {
  int acc = x;
  for (int i = 1; i <= 5; ++i) acc += i * 3;
  return acc;
}

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::string path = argv[1];
  std::string tmp_p = path + ".tmp";
  std::signal(SIGTERM, on_sig);
  uint64_t ticks = 0;
  while (!g_stop.load()) {
    int a = mod_a_val();
    int b = mod_b_val();
    int t = tier_target_compute(10);
    ++ticks;
    std::ofstream ofs(tmp_p);
    ofs << "{\"a\":" << a << ",\"b\":" << b << ",\"sum\":" << (a + b)
        << ",\"tier_res\":" << t << ",\"ticks\":" << ticks << "}\n";
    ofs.close();
    std::rename(tmp_p.c_str(), path.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return 0;
}
""",
        )

        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")
        a_v1 = tc.compile_cxx_bitcode(tmp / "mod_a_v1.cc", tmp / "mod_a_v1.o")
        b_v1 = tc.compile_cxx_bitcode(tmp / "mod_b_v1.cc", tmp / "mod_b_v1.o")
        a_v2 = tc.compile_cxx_bitcode(tmp / "mod_a_v2.cc", tmp / "mod_a_v2.o")
        b_v2 = tc.compile_cxx_bitcode(tmp / "mod_b_v2.cc", tmp / "mod_b_v2.o")
        a_v3 = tc.compile_cxx_bitcode(tmp / "mod_a_v3.cc", tmp / "mod_a_v3.o")
        b_bad = tc.compile_cxx_bitcode(tmp / "mod_b_bad.cc", tmp / "mod_b_bad.o")

        manifest = tmp / "multi_tier.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(a_v1), str(b_v1),
            "-lstdc++",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-multi-tier")
        state_file = tmp / "state.json"
        merged_env = os.environ.copy()
        merged_env.update(env)
        proc = subprocess.Popen(
            [
                str(bins.llvmvm), "run",
                "--tier=1",
                "--trace-ir=tier_target_compute",
                "--no-cache",
                str(manifest), "--", str(state_file),
            ],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1)
        pid = procs[0]["pid"]

        # Baseline v1: a=30, b=70, tier_res=10+45=55
        st1 = wait_state(state_file, lambda s: s["a"] == 30 and s["b"] == 70, "v1 baseline")
        assert st1["tier_res"] == 55

        # 1. Atomic multi-module swap (v1 -> v2: a=85, b=15 in ONE transaction!)
        r_multi = tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), str(a_v2), str(b_v2)],
            env=env,
        )
        print(f"Atomic multi-module swap: {r_multi.stdout.strip()}")
        st2 = wait_state(state_file, lambda s: s["a"] == 85 and s["b"] == 15, "v2 atomic multi-swap")
        assert st2["sum"] == 100

        # 2. Atomic all-or-nothing rejection: valid a_v3 + broken b_bad -> NEITHER swaps!
        r_bad = tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), str(a_v3), str(b_bad)],
            env=env,
            check=False,
        )
        parsed = tc.parse_json_from_output(r_bad.stdout)
        assert (r_bad.returncode != 0) or (isinstance(parsed, dict) and parsed.get("ok") is False), (
            f"Expected multi-module swap with broken b_bad to fail atomically! out={r_bad.stdout}"
        )
        time.sleep(0.1)
        st_still_v2 = json.loads(state_file.read_text())
        assert st_still_v2["a"] == 85 and st_still_v2["b"] == 15, (
            f"Atomic multi-module swap partially mutated mod_a despite mod_b failure! {st_still_v2}"
        )

        # 3. Live `llvmvm-ctl tier` switch: Tier 1 -> Tier 0 (with --trace-ir) -> Tier 1!
        r_t0 = tc.run_cmd(
            [str(bins.llvmvm_ctl), "tier", "--pid", str(pid), "tier_target_compute", "0"],
            env=env,
        )
        print(f"Switch to Tier 0: {r_t0.stdout.strip()}")
        insp0 = tc.run_cmd(
            [str(bins.llvmvm_ctl), "inspect", str(pid), "--symbol", "tier_target_compute"],
            env=env,
        ).stdout
        print(f"Inspect after tier=0: {insp0.strip()}")
        ticks_before = json.loads(state_file.read_text())["ticks"]
        st_t0 = wait_state(
            state_file,
            lambda s: s["ticks"] >= ticks_before + 4 and s["tier_res"] == 55,
            "running in Tier 0",
        )
        assert st_t0["tier_res"] == 55

        # Switch back to Tier 1!
        r_t1 = tc.run_cmd(
            [str(bins.llvmvm_ctl), "tier", "--pid", str(pid), "tier_target_compute", "1"],
            env=env,
        )
        print(f"Switch back to Tier 1: {r_t1.stdout.strip()}")
        ticks_before2 = json.loads(state_file.read_text())["ticks"]
        st_t1 = wait_state(
            state_file,
            lambda s: s["ticks"] >= ticks_before2 + 4 and s["tier_res"] == 55,
            "running back in Tier 1",
        )
        assert st_t1["tier_res"] == 55

        # 4. O(1) rollback of mod_a back to generation 1 (30)
        mod_out = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env).stdout
        mod_a_id = "mod_a_v1.o#0"
        mods = tc.parse_json_from_output(mod_out)
        if isinstance(mods, list):
            for m in mods:
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "mod_a_v1" in mid:
                    mod_a_id = mid
                    break
        tc.run_cmd([str(bins.llvmvm_ctl), "rollback", "--pid", str(pid), mod_a_id], env=env)
        st_rb = wait_state(state_file, lambda s: s["a"] == 30, "mod_a rollback to v1")
        assert st_rb["a"] == 30 and st_rb["b"] == 15

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=10)
        assert proc.returncode == 0, f"Process exited {proc.returncode}\nstderr={err}"
        print("PASS: m2_atomic_multi_tier (atomic multi-module swap, all-or-nothing reject, live Tier 1<->0, rollback OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
