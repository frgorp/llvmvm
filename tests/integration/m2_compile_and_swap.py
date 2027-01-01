#!/usr/bin/env python3
"""M2 Regression: Multi-file parallel compile-and-swap (PCH hit, header invalidation, --opt=0 --no-pch, --build-cmd, --ninja)."""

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


def find_ninja_dir() -> str | None:
    cand = tc.CHROMIUM_SRC / "third_party/ninja"
    if (cand / "ninja").is_file():
        return str(cand)
    found = shutil.which("ninja")
    return str(Path(found).parent) if found else None


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_compile_and_swap_"))
    proc = None
    try:
        src_dir = tmp / "src"
        out_dir = tmp / "out"
        pch_dir = tmp / "pch"
        src_dir.mkdir()
        out_dir.mkdir()

        # Shared header included in preamble of all 3 TUs (tests PCH + header invalidation!)
        defs_h = src_dir / "defs.h"
        tc.write_text(defs_h, "#pragma once\n#define HDR_BONUS 10\n")

        def write_tu(idx: int, val: int) -> Path:
            p = src_dir / f"part{idx}.cc"
            tc.write_text(
                p,
                f"""// Preamble comment for PCH split
#include <cstdint>
#include "defs.h"

extern "C" int64_t part{idx}_val() {{
  return {val} + HDR_BONUS;
}}
""",
            )
            return p

        p1 = write_tu(1, 1)
        p2 = write_tu(2, 2)
        p3 = write_tu(3, 3)

        tc.write_text(
            src_dir / "main.cc",
            r"""#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

extern "C" int64_t part1_val();
extern "C" int64_t part2_val();
extern "C" int64_t part3_val();

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::string path = argv[1];
  std::string tmp_p = path + ".tmp";
  std::signal(SIGTERM, on_sig);
  while (!g_stop.load()) {
    std::ofstream ofs(tmp_p);
    ofs << "{\"p1\":" << part1_val()
        << ",\"p2\":" << part2_val()
        << ",\"p3\":" << part3_val() << "}\n";
    ofs.close();
    std::rename(tmp_p.c_str(), path.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return 0;
}
""",
        )

        # Write a real Ninja build file in out_dir (mirrors Chromium's relative ../src/*.cc layout)
        gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
        cflags = (
            f"{gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
            f"-fwhole-program-vtables -Wa,--crel,--allow-experimental-crel -g1 "
            f"-fno-exceptions -fno-rtti -I../src"
        )
        tc.write_text(
            out_dir / "build.ninja",
            f"""rule cxx
  command = {tc.CLANGXX} -MMD -MF $out.d {cflags} -c $in -o $out
  depfile = $out.d
  deps = gcc

build obj/main.o: cxx ../src/main.cc
build obj/part1.o: cxx ../src/part1.cc
build obj/part2.o: cxx ../src/part2.cc
build obj/part3.o: cxx ../src/part3.cc
""",
        )

        ninja_dir = find_ninja_dir()
        env_extra = {}
        if ninja_dir:
            env_extra["PATH"] = ninja_dir + os.pathsep + os.environ.get("PATH", "")

        # Compile initial objects via ninja (or direct clang++ fallback if ninja absent)
        if ninja_dir:
            tc.run_cmd(
                [str(Path(ninja_dir) / "ninja"), "-C", str(out_dir),
                 "obj/main.o", "obj/part1.o", "obj/part2.o", "obj/part3.o"],
                env=env_extra,
            )
        else:
            for name in ("main", "part1", "part2", "part3"):
                tc.compile_cxx_bitcode(src_dir / f"{name}.cc", out_dir / f"obj/{name}.o", extra_flags=[f"-I{src_dir}"])

        manifest = out_dir / "cas_test.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(out_dir),
            "obj/main.o", "obj/part1.o", "obj/part2.o", "obj/part3.o",
            "-lstdc++",
        ], cwd=out_dir)

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-cas")
        env.update(env_extra)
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
        wait_state(state_file, lambda s: s == {"p1": 11, "p2": 12, "p3": 13}, "v1 baseline")

        # 1. Multi-file parallel compile-and-swap (cold auto-preamble PCH!)
        write_tu(1, 100)
        write_tu(2, 200)
        write_tu(3, 300)
        r1 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile-and-swap",
                "--pid", str(pid), "--out-dir", str(out_dir),
                "--pch-dir", str(pch_dir), "--json",
                str(p1), str(p2), str(p3),
            ],
            env=env,
        )
        parsed1 = tc.parse_json_from_output(r1.stdout)
        print(f"1. Parallel 3-file compile-and-swap (cold PCH): {r1.stdout.strip()[:260]}")
        assert "timings_ms" in r1.stdout, f"Expected timings_ms in compile-and-swap --json: {r1.stdout}"
        assert parsed1 is not None
        pch_files = list(pch_dir.glob("*.pch"))
        assert len(pch_files) >= 1, f"Expected cached .pch files in {pch_dir}"
        wait_state(state_file, lambda s: s == {"p1": 110, "p2": 210, "p3": 310}, "v2 parallel 3-file swap")

        # 2. Warm PCH hit on repeat edit to part1.cc (preamble unchanged!)
        write_tu(1, 111)
        r2 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile-and-swap",
                "--pid", str(pid), "--out-dir", str(out_dir),
                "--pch-dir", str(pch_dir), "--json",
                str(p1),
            ],
            env=env,
        )
        print(f"2. Warm PCH edit part1.cc: {r2.stdout.strip()[:220]}")
        assert '"pch": "hit"' in r2.stdout or '"pch":"hit"' in r2.stdout, (
            f"Expected warm PCH hit on repeat edit, got:\n{r2.stdout}"
        )
        wait_state(state_file, lambda s: s == {"p1": 121, "p2": 210, "p3": 310}, "v3 warm PCH hit")

        # 3. Header-mtime PCH invalidation: edit defs.h (HDR_BONUS 10 -> 50) & bump mtime!
        tc.write_text(defs_h, "#pragma once\n#define HDR_BONUS 50\n")
        future_ns = time.time_ns() + 2_000_000_000
        os.utime(defs_h, ns=(future_ns, future_ns))
        write_tu(1, 111)  # Body unchanged; only header changed!
        r3 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile-and-swap",
                "--pid", str(pid), "--out-dir", str(out_dir),
                "--pch-dir", str(pch_dir),
                str(p1),
            ],
            env=env,
        )
        print(f"3. Header-mtime PCH invalidation: {r3.stdout.strip()[:220]}")
        assert "pch=miss" in r3.stdout, f"Expected PCH invalidation (pch=miss) after header edit:\n{r3.stdout}"
        wait_state(state_file, lambda s: s == {"p1": 161, "p2": 210, "p3": 310}, "v4 header-invalidated PCH")

        # 4. --opt=0 --no-pch local compile-and-swap mode
        write_tu(2, 222)
        tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile-and-swap",
                "--pid", str(pid), "--out-dir", str(out_dir),
                "--opt=0", "--no-pch",
                str(p2),
            ],
            env=env,
        )
        wait_state(state_file, lambda s: s == {"p1": 161, "p2": 272, "p3": 310}, "v5 --opt=0 --no-pch")

        # 5. --build-cmd external build backend ({out_dir} and {targets} substitution)
        if ninja_dir:
            build_log = tmp / "build_cmd_targets.txt"
            wrapper = tmp / "custom_build.sh"
            tc.write_text(
                wrapper,
                f"""#!/usr/bin/env bash
set -euo pipefail
echo "$@" > "{build_log}"
out="$1"; shift
exec "{Path(ninja_dir) / 'ninja'}" -C "$out" "$@"
""",
            )
            wrapper.chmod(0o755)

            write_tu(3, 333)
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile-and-swap",
                    "--pid", str(pid), "--out-dir", str(out_dir),
                    "--build-cmd", f"{wrapper} {{out_dir}} {{targets}}",
                    str(p3),
                ],
                env=env,
            )
            logged = build_log.read_text().strip()
            print(f"5. --build-cmd invoked with: {logged}")
            assert "obj/part3.o" in logged
            wait_state(state_file, lambda s: s == {"p1": 161, "p2": 272, "p3": 383}, "v6 --build-cmd")

            # 6. --ninja external build backend
            write_tu(1, 500)
            write_tu(2, 600)
            # Ensure plain `ninja` is selected cleanly even if autoninja is absent
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile-and-swap",
                    "--pid", str(pid), "--out-dir", str(out_dir),
                    "--ninja",
                    str(p1), str(p2),
                ],
                env=env,
            )
            wait_state(state_file, lambda s: s == {"p1": 550, "p2": 650, "p3": 383}, "v7 --ninja")

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=10)
        assert proc.returncode == 0, f"Process exited rc={proc.returncode}\nstderr={err}"
        print("PASS: m2_compile_and_swap (parallel 3-file, PCH cold/warm/header-invalidation, --opt=0 --no-pch, --build-cmd, --ninja OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
