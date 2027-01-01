#!/usr/bin/env python3
"""M2 Regression: -O0 -g0 bitcode swapped into -O2 -g1 live process + sequential 3-TU swap with shared linkonce_odr templates."""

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
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_o0_into_o2_"))
    proc = None
    try:
        # Shared header with template helpers that get emitted as linkonce_odr in all 3 TUs
        # (and extra un-inlined linkonce_odr helpers at -O0!).
        tc.write_text(
            tmp / "shared.h",
            r"""#pragma once
#include <cstdint>
#include <string>
#include <vector>

template <typename T>
struct Accumulator {
  T bias;
  T apply(T x) const { return (x + bias) * 2; }
  std::size_t vec_len(int n) const {
    std::vector<T> v(static_cast<std::size_t>(n), bias);
    return v.size();
  }
};

struct Widget {
  int32_t width;
  int32_t height;
  int32_t area() const { return width * height; }
};

extern "C" int64_t tu1_eval(int64_t x);
extern "C" int64_t tu2_eval(int64_t x);
extern "C" int64_t tu3_eval(int64_t x);
""",
        )

        def write_tu(name: str, bias: int, add: int, extra: int) -> Path:
            p = tmp / f"{name}.cc"
            fn = name.split("_")[0] + "_eval"
            tc.write_text(
                p,
                f"""#include "shared.h"
extern "C" int64_t {fn}(int64_t x) {{
  Accumulator<int64_t> acc{{{bias}}};
  Widget w{{3, 4}};
  return acc.apply(x) + static_cast<int64_t>(acc.vec_len(2)) + w.area() + {add} + {extra};
}}
""",
            )
            return p

        # v1: compiled with Chromium-like -O2 -g1 -flto=thin -fsplit-lto-unit
        tu1_v1 = tc.compile_cxx_bitcode(
            write_tu("tu1_v1", 1, 10, 0), tmp / "tu1.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )
        tu2_v1 = tc.compile_cxx_bitcode(
            write_tu("tu2_v1", 2, 20, 0), tmp / "tu2.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )
        tu3_v1 = tc.compile_cxx_bitcode(
            write_tu("tu3_v1", 3, 30, 0), tmp / "tu3.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )

        # v2: compiled with -O0 -g0 -fno-split-lto-unit -fno-whole-program-vtables (emits extra linkonce_odr!)
        fast_o0 = ["-g0", "-fno-split-lto-unit", "-fno-whole-program-vtables", f"-I{tmp}"]
        tu1_v2 = tc.compile_cxx_bitcode(
            write_tu("tu1_v2", 1, 10, 100), tmp / "tu1_v2.o", opt_level="-O0", extra_flags=fast_o0
        )
        tu2_v2 = tc.compile_cxx_bitcode(
            write_tu("tu2_v2", 2, 20, 200), tmp / "tu2_v2.o", opt_level="-O0", extra_flags=fast_o0
        )
        tu3_v2 = tc.compile_cxx_bitcode(
            write_tu("tu3_v2", 3, 30, 300), tmp / "tu3_v2.o", opt_level="-O0", extra_flags=fast_o0
        )

        # v3: fast -O2 -g0 (matching default fast-local compile-and-swap flags!)
        fast_o2 = ["-g0", "-fno-split-lto-unit", "-fno-whole-program-vtables", f"-I{tmp}"]
        tu1_v3 = tc.compile_cxx_bitcode(
            write_tu("tu1_v3", 1, 10, 1000), tmp / "tu1_v3.o", opt_level="-O2", extra_flags=fast_o2
        )
        tu2_v3 = tc.compile_cxx_bitcode(
            write_tu("tu2_v3", 2, 20, 2000), tmp / "tu2_v3.o", opt_level="-O2", extra_flags=fast_o2
        )
        tu3_v3 = tc.compile_cxx_bitcode(
            write_tu("tu3_v3", 3, 30, 3000), tmp / "tu3_v3.o", opt_level="-O2", extra_flags=fast_o2
        )

        tc.write_text(
            tmp / "main.cc",
            r"""#include "shared.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::string path = argv[1];
  std::string tmp_p = path + ".tmp";
  std::signal(SIGTERM, on_sig);
  while (!g_stop.load()) {
    std::ofstream ofs(tmp_p);
    ofs << "{\"t1\":" << tu1_eval(5)
        << ",\"t2\":" << tu2_eval(5)
        << ",\"t3\":" << tu3_eval(5) << "}\n";
    ofs.close();
    std::rename(tmp_p.c_str(), path.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return 0;
}
""",
        )
        main_o = tc.compile_cxx_bitcode(
            tmp / "main.cc", tmp / "main.o", opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"]
        )

        manifest = tmp / "o0o2.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(tu1_v1), str(tu2_v1), str(tu3_v1),
            "-lstdc++",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-o0-o2")
        state_file = tmp / "state.json"
        merged_env = os.environ.copy()
        merged_env.update(env)
        proc = subprocess.Popen(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest), "--", str(state_file)],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1)
        pid = procs[0]["pid"]

        # Expected v1: t1=(5+1)*2+2+12+10=36, t2=(5+2)*2+2+12+20=48, t3=(5+3)*2+2+12+30=60
        wait_state(state_file, lambda s: s == {"t1": 36, "t2": 48, "t3": 60}, "v1 (-O2 -g1)")

        # 1. Sequential 3-TU swap with -O0 -g0 bitcode (shared linkonce_odr templates!)
        for mod_id, obj in [("tu1.o#0", tu1_v2), ("tu2.o#0", tu2_v2), ("tu3.o#0", tu3_v2)]:
            r = tc.run_cmd(
                [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", mod_id, str(obj)],
                env=env,
            )
            print(f"Sequential -O0 -g0 swap {mod_id}: {r.stdout.strip()}")
        wait_state(state_file, lambda s: s == {"t1": 136, "t2": 248, "t3": 360}, "v2 (-O0 -g0 sequential)")

        # 2. Atomic 3-TU batch swap with -O2 -g0 bitcode (gen 3!)
        r_batch = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "swap", "--pid", str(pid),
                "--module", "tu1.o#0", str(tu1_v3),
                "--module", "tu2.o#0", str(tu2_v3),
                "--module", "tu3.o#0", str(tu3_v3),
            ],
            env=env,
        )
        print(f"Atomic 3-TU -O2 -g0 batch swap: {r_batch.stdout.strip()}")
        wait_state(state_file, lambda s: s == {"t1": 1036, "t2": 2048, "t3": 3060}, "v3 (-O2 -g0 atomic batch)")

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=10)
        assert proc.returncode == 0, f"Process exited rc={proc.returncode}\nstderr={err}"
        print("PASS: m2_o0_into_o2_swap (-O0 -g0 sequential 3-TU + -O2 -g0 atomic batch swap OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
