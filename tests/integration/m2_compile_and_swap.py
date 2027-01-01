#!/usr/bin/env python3
"""M2 Regression: Multi-file parallel compile-and-swap (PCH hit, header invalidation, --opt=0 --no-pch, --build-cmd, --ninja)."""

from __future__ import annotations

import json
import os
import shlex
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


def count_bitcode_modules(obj_path: Path) -> int:
    """Counts top-level MODULE_BLOCK records in an LLVM bitcode file (2 for split-LTO)."""
    if not Path(tc.LLVM_BCANALYZER).is_file():
        return -1
    out = tc.run_cmd([tc.LLVM_BCANALYZER, "--dump", str(obj_path)]).stdout
    return out.count("<MODULE_BLOCK ")


def test_standalone_compile(bins: tc.BuildBins, ninja_dir: str | None) -> None:
    """Tests `llvmvm-ctl compile` (default --in-place preserving split-LTO #0/#1, PCH hit, --out-obj-dir, atomic failure)."""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_ctl_compile_"))
    try:
        src_dir = tmp / "src"
        out_dir = tmp / "out"
        pch_dir = tmp / "pch"
        stage_dir = tmp / "staged"
        cache_dir = tmp / "objcache"
        src_dir.mkdir()
        (out_dir / "obj").mkdir(parents=True)

        defs_h = src_dir / "poly.h"
        tc.write_text(
            defs_h,
            r"""#pragma once
struct Poly {
  virtual ~Poly() = default;
  virtual const char* tag() const;
  virtual int value() const;
};
Poly* make_poly();
""",
        )

        poly_cc = src_dir / "poly.cc"
        def write_poly(tag: str, val: int) -> None:
            tc.write_text(
                poly_cc,
                f"""// Preamble for PCH
#include <cstdint>
#include "poly.h"
const char* Poly::tag() const {{ return "{tag}"; }}
int Poly::value() const {{ return {val}; }}
Poly* make_poly() {{ return new Poly(); }}
""",
            )

        write_poly("POLY_V1", 10)
        main_cc = src_dir / "main.cc"
        tc.write_text(
            main_cc,
            r"""#include "poly.h"
#include <cstdio>
#include <memory>
int main() {
  std::unique_ptr<Poly> p(make_poly());
  std::printf("%s:%d\n", p->tag(), p->value());
  return 0;
}
""",
        )

        gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
        cflags = (
            f"{gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
            f"-fwhole-program-vtables -fvisibility=hidden -g1 "
            f"-fno-exceptions -fno-rtti -I../src"
        )
        tc.write_text(
            out_dir / "build.ninja",
            f"""rule cxx
  command = {tc.CLANGXX} -MMD -MF $out.d {cflags} -c $in -o $out
  depfile = $out.d
  deps = gcc

build obj/main.o: cxx ../src/main.cc
build obj/poly.o: cxx ../src/poly.cc
""",
        )

        env = {}
        if ninja_dir:
            env["PATH"] = ninja_dir + os.pathsep + os.environ.get("PATH", "")

        # 1. Cold `llvmvm-ctl compile` (default --in-place, no live process needed!)
        r_cold = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--pch-dir", str(pch_dir), "--json",
                str(main_cc), str(poly_cc),
            ],
            env=env,
        )
        j_cold = json.loads(r_cold.stdout)
        assert j_cold.get("ok") is True and j_cold.get("in_place") is True, j_cold
        poly_cold = next(f for f in j_cold["files"] if f["source"].endswith("poly.cc"))
        assert poly_cold.get("pch") == "miss", poly_cold
        assert poly_cold.get("pch_ms", 0) > 0 and poly_cold.get("body_ms", 0) > 0, poly_cold
        poly_o = out_dir / "obj/poly.o"
        main_o = out_dir / "obj/main.o"
        assert poly_o.is_file() and main_o.is_file()
        n_mods_v1 = count_bitcode_modules(poly_o)
        if n_mods_v1 != -1:
            assert n_mods_v1 == 2, f"Expected split-LTO 2 sub-modules on --in-place, got {n_mods_v1}"

        # 2. Index with llvmvm-index & run one-shot llvmvm (populates ObjectCache)
        manifest = out_dir / "poly.llvmvm.manifest"
        tc.run_cmd(
            [
                str(bins.llvmvm_index), "-o", str(manifest),
                "--base-dir", str(out_dir), "obj/main.o", "obj/poly.o", "-lstdc++",
            ],
            cwd=out_dir,
        )
        # Ensure initial .o timestamps are strictly older than manifest, and manifest is older than now
        now_ns = time.time_ns()
        os.utime(poly_o, ns=(now_ns - 4_000_000_000, now_ns - 4_000_000_000))
        os.utime(main_o, ns=(now_ns - 4_000_000_000, now_ns - 4_000_000_000))
        os.utime(manifest, ns=(now_ns - 2_000_000_000, now_ns - 2_000_000_000))

        _, _, run_env = tc.make_session_env(tmp, session_id="compile-v1")
        out1 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=run_env,
        ).stdout.strip()
        assert out1 == "POLY_V1:10", f"Expected POLY_V1:10, got {out1!r}"

        # 3. Edit poly.cc -> `llvmvm-ctl compile` (warm PCH hit, atomic inode replace, still 2 sub-modules!)
        ino_before = poly_o.stat().st_ino
        write_poly("POLY_V2", 42)
        r_warm = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--pch-dir", str(pch_dir), "--json",
                str(poly_cc),
            ],
            env=env,
        )
        j_warm = json.loads(r_warm.stdout)
        assert j_warm.get("ok") is True and j_warm["files"][0].get("pch") == "hit", j_warm
        assert "pch_ms" not in j_warm["files"][0] and j_warm["files"][0].get("body_ms", 0) > 0, j_warm
        assert poly_o.stat().st_ino != ino_before, "Expected atomic rename to replace inode"
        n_mods_v2 = count_bitcode_modules(poly_o)
        if n_mods_v2 != -1:
            assert n_mods_v2 == 2, f"Expected split-LTO preserved (2 sub-modules) after warm --in-place, got {n_mods_v2}"

        # Re-run one-shot llvmvm WITHOUT re-indexing! Stale ObjectCache must pick up POLY_V2:42!
        _, _, run_env2 = tc.make_session_env(tmp, session_id="compile-v2")
        out2 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=run_env2,
        ).stdout.strip()
        assert out2 == "POLY_V2:42", f"Expected POLY_V2:42 after --in-place without re-index, got {out2!r}"

        # 4. --out-obj-dir leaves obj/poly.o untouched and strips split-LTO by default (1 sub-module)
        st_before = poly_o.stat()
        r_stage = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--out-obj-dir", str(stage_dir),
                "--pch-dir", str(pch_dir), "--json",
                str(poly_cc),
            ],
            env=env,
        )
        j_stage = json.loads(r_stage.stdout)
        assert j_stage.get("ok") is True and j_stage.get("in_place") is False, j_stage
        assert poly_o.stat().st_ino == st_before.st_ino and poly_o.stat().st_mtime_ns == st_before.st_mtime_ns
        staged_o = Path(j_stage["files"][0]["output_path"])
        assert staged_o.is_file()
        n_mods_stage = count_bitcode_modules(staged_o)
        if n_mods_stage != -1:
            assert n_mods_stage == 1, f"Expected 1 sub-module for --out-obj-dir default, got {n_mods_stage}"

        # 5. Failed 2-file batch leaves existing .o untouched and emits 0 stray *.llvmvm-tmp.* files
        main_ino_before = main_o.stat().st_ino
        tc.write_text(poly_cc, '#include "poly.h"\nint broken = ;\n')
        r_fail = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--no-pch",
                str(main_cc), str(poly_cc),
            ],
            env=env,
            check=False,
        )
        assert r_fail.returncode != 0, "Expected syntax error batch to fail"
        assert main_o.stat().st_ino == main_ino_before, "Failed batch partially overwrote main.o!"
        strays = list((out_dir / "obj").glob("*.llvmvm-tmp.*"))
        assert not strays, f"Leftover temp files after failed batch: {strays}"

        # 6. Mutual exclusion: --in-place and --out-obj-dir rejected
        r_mutex = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--in-place", "--out-obj-dir", str(stage_dir),
                str(main_cc),
            ],
            env=env,
            check=False,
        )
        assert r_mutex.returncode != 0, "Expected --in-place + --out-obj-dir to be rejected"

        # 7. Restore poly.cc and verify sequential vs parallel cold PCH warmup (pch_ms/body_ms + text output + warm hit)
        write_poly("POLY_V3", 99)
        for mode_label, flag_val in (("seq", "0"), ("par", "1")):
            pdir = tmp / f"pch_{mode_label}"
            env_m = dict(env)
            env_m["LLVMVM_PCH_PARALLEL_WARMUP"] = flag_val
            rc_m = tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out_dir), "--pch-dir", str(pdir), "--json",
                    str(poly_cc),
                ],
                env=env_m,
            )
            jm = json.loads(rc_m.stdout)
            fm = jm["files"][0]
            assert jm.get("ok") is True and fm.get("pch") == "miss", jm
            assert fm.get("pch_ms", 0) > 0 and fm.get("body_ms", 0) > 0, fm
            # Next invocation against the same pch dir must hit the published PCH
            rw_m = tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out_dir), "--pch-dir", str(pdir), "--json",
                    str(poly_cc),
                ],
                env=env_m,
            )
            jw_m = json.loads(rw_m.stdout)
            assert jw_m.get("ok") is True and jw_m["files"][0].get("pch") == "hit", jw_m

        # 8. Text-mode cold PCH reports [pch=...ms tu=...ms], plus compile --build-cmd= and $NINJA
        pdir_txt = tmp / "pch_txt"
        env_txt = dict(env)
        env_txt["LLVMVM_PCH_PARALLEL_WARMUP"] = "1"
        r_txt = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "compile",
                "--out-dir", str(out_dir), "--pch-dir", str(pdir_txt),
                str(poly_cc),
            ],
            env=env_txt,
        )
        assert "pch=miss" in r_txt.stdout and "[pch=" in r_txt.stdout and "tu=" in r_txt.stdout, r_txt.stdout

        if ninja_dir:
            ninja_bin = str(Path(ninja_dir) / "ninja")
            ctl_log = tmp / "compile_wrapper.log"
            w_cmd = tmp / "compile_wrap.sh"
            tc.write_text(
                w_cmd,
                f"#!/bin/sh\necho \"$1\" >> {shlex.quote(str(ctl_log))}\nshift\n"
                f"exec {shlex.quote(ninja_bin)} \"$@\"\n",
            )
            w_cmd.chmod(0o755)
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out_dir),
                    f"--build-cmd={w_cmd} eq -C {{out_dir}} {{targets}}",
                    str(poly_cc),
                ],
                env=env,
            )
            w_nj = tmp / "compile_ninja.sh"
            tc.write_text(
                w_nj,
                f"#!/bin/sh\necho ninja_env >> {shlex.quote(str(ctl_log))}\n"
                f"exec {shlex.quote(ninja_bin)} \"$@\"\n",
            )
            w_nj.chmod(0o755)
            env_nj = dict(env)
            env_nj["NINJA"] = str(w_nj)
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out_dir), "--ninja",
                    str(poly_cc),
                ],
                env=env_nj,
            )
            logged = ctl_log.read_text().strip().splitlines()
            assert logged == ["eq", "ninja_env"], f"unexpected compile wrapper log: {logged}"

        print("PASS: standalone `llvmvm-ctl compile` (split-LTO --in-place, warm/parallel PCH, pch_ms/body_ms, --build-cmd=, $NINJA, --out-obj-dir, atomic failure, mutex OK)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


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
        test_standalone_compile(bins, ninja_dir)
        print("PASS: m2_compile_and_swap (parallel 3-file, PCH cold/warm/header-invalidation, --opt=0 --no-pch, --build-cmd, --ninja, standalone compile OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
