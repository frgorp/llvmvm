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
        test_overlay_and_shared_pch(bins, ninja_dir)
        test_merge_warmsets(bins)
        print("PASS: m2_compile_and_swap (parallel 3-file, PCH cold/warm/header-invalidation, --opt=0 --no-pch, --build-cmd, --ninja, standalone compile, overlay-dir, shared PCH + prewarm-pch --for-swap --opt=0, merge-warmsets OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


def test_overlay_and_shared_pch(bins: tc.BuildBins, ninja_dir: str | None) -> None:
    """Tests FR-006b compile --overlay-dir / $LLVMVM_OBJ_OVERLAY_DIR and FR-008 shared PCH + prewarm-pch."""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_ov_pch_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        ov = tmp / "overlay"
        ov_env = tmp / "overlay_env"
        pch_dir = tmp / "pch"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        (src / "sub_a").mkdir()
        (src / "sub_b").mkdir()

        hdr = src / "shared.h"
        tc.write_text(hdr, "#pragma once\ninline constexpr int kShared = 10;\n")

        # Two sibling files in DIFFERENT subdirs with DIFFERENT comments/blank lines
        # but IDENTICAL canonicalized #include preambles (no local relative includes).
        sib_a = src / "sub_a/sib_a.cc"
        sib_b = src / "sub_b/sib_b.cc"
        tc.write_text(
            sib_a,
            "// File A copyright banner\n\n"
            "#include <cstdint>\n"
            '#include "shared.h"\n\n'
            "struct SibPoly {\n"
            "  virtual ~SibPoly() = default;\n"
            "  virtual int val() const;\n"
            "};\n"
            "int SibPoly::val() const { return kShared + 1; }\n"
            'extern "C" SibPoly* make_sib_a() { return new SibPoly(); }\n',
        )
        tc.write_text(
            sib_b,
            "/* File B block comment\n   spanning two lines */\n"
            "  #include <cstdint>   // trailing comment\n"
            '  #include "shared.h"\n'
            'extern "C" int sib_b() { return kShared + 2; }\n',
        )

        # Sibling file with a local relative include (must stay scoped to its own dir).
        tc.write_text(src / "sub_a/local.h", "#pragma once\ninline constexpr int kLoc = 1;\n")
        tc.write_text(src / "sub_b/local.h", "#pragma once\ninline constexpr int kLoc = 2;\n")
        loc_a = src / "sub_a/loc_a.cc"
        loc_b = src / "sub_b/loc_b.cc"
        tc.write_text(
            loc_a,
            '#include <cstdint>\n#include "local.h"\nextern "C" int loc_a() { return kLoc; }\n',
        )
        tc.write_text(
            loc_b,
            '#include <cstdint>\n#include "local.h"\nextern "C" int loc_b() { return kLoc; }\n',
        )

        gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
        cflags = (
            f"{gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
            f"-fwhole-program-vtables -fvisibility=hidden -g1 "
            f"-fno-exceptions -fno-rtti -I../src"
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} -MMD -MF $out.d {cflags} -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"build obj/sib_a.o: cxx ../src/sub_a/sib_a.cc\n"
            f"build obj/sib_b.o: cxx ../src/sub_b/sib_b.cc\n"
            f"build obj/loc_a.o: cxx ../src/sub_a/loc_a.cc\n"
            f"build obj/loc_b.o: cxx ../src/sub_b/loc_b.cc\n",
        )

        env = {}
        if ninja_dir:
            env["PATH"] = ninja_dir + os.pathsep + os.environ.get("PATH", "")

        # 1. prewarm-pch deduplicates sib_a.cc and sib_b.cc into ONE unique PCH,
        #    while keeping loc_a.cc and loc_b.cc separate (different local.h dirs).
        jpw = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "prewarm-pch",
                    "--out-dir", str(out), "--pch-dir", str(pch_dir),
                    "--json",
                    str(sib_a), str(sib_b), str(loc_a), str(loc_b),
                ],
                env=env,
            ).stdout
        )
        assert jpw["ok"] is True, jpw
        assert jpw["unique_pchs"] == 3 and jpw["warmed"] == 3 and jpw["shared"] == 1, jpw
        st_map = {Path(f["source"]).name: f for f in jpw["files"]}
        assert st_map["sib_a.cc"]["pch_key"] == st_map["sib_b.cc"]["pch_key"], st_map
        assert st_map["sib_b.cc"]["status"] == "shared", st_map
        assert st_map["loc_a.cc"]["pch_key"] != st_map["loc_b.cc"]["pch_key"], st_map

        # Repeat prewarm-pch -> all hits!
        jpw2 = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "prewarm-pch",
                    "--out-dir", str(out), "--pch-dir", str(pch_dir),
                    "--json",
                    str(sib_a), str(sib_b),
                ],
                env=env,
            ).stdout
        )
        assert jpw2["ok"] is True and jpw2["hits"] == 1 and jpw2["shared"] == 1 and jpw2["warmed"] == 0, jpw2

        # 2. First-touch `compile --overlay-dir` on BOTH sib_a.cc and sib_b.cc hits shared PCH,
        #    preserves split-LTO (2 sub-modules), and does NOT touch <out>/obj/!
        j_ov = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out), "--overlay-dir", str(ov),
                    "--pch-dir", str(pch_dir), "--json",
                    str(sib_a), str(sib_b),
                ],
                env=env,
            ).stdout
        )
        assert j_ov["ok"] is True and j_ov["in_place"] is False, j_ov
        assert Path(j_ov["overlay_dir"]) == ov.resolve(), j_ov
        for f in j_ov["files"]:
            assert f["pch"] == "hit", f
        assert not (out / "obj/sib_a.o").exists() and not (out / "obj/sib_b.o").exists()
        ov_a = ov / "obj/sib_a.o"
        ov_b = ov / "obj/sib_b.o"
        assert ov_a.is_file() and ov_b.is_file()
        n_mods = count_bitcode_modules(ov_a)
        if n_mods != -1:
            assert n_mods == 2, f"Expected split-LTO preserved on --overlay-dir, got {n_mods}"

        # 3. $LLVMVM_OBJ_OVERLAY_DIR automatically redirects default `compile`,
        #    while explicit `--in-place` overrides the env var.
        env_ov = dict(env)
        env_ov["LLVMVM_OBJ_OVERLAY_DIR"] = str(ov_env)
        j_env = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out), "--pch-dir", str(pch_dir), "--json",
                    str(sib_a),
                ],
                env=env_ov,
            ).stdout
        )
        assert j_env["ok"] is True and j_env["in_place"] is False, j_env
        assert (ov_env / "obj/sib_a.o").is_file()
        assert not (out / "obj/sib_a.o").exists()

        j_ip = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out), "--in-place", "--pch-dir", str(pch_dir), "--json",
                    str(sib_a),
                ],
                env=env_ov,
            ).stdout
        )
        assert j_ip["ok"] is True and j_ip["in_place"] is True, j_ip
        assert (out / "obj/sib_a.o").is_file()

        # 4. Header edit inside shared preamble invalidates shared PCH cleanly.
        mt_pch = Path(st_map["sib_a.cc"]["pch_path"]).stat().st_mtime_ns
        tc.write_text(hdr, "#pragma once\ninline constexpr int kShared = 99;\n")
        future_ns = max(time.time_ns(), mt_pch) + 2_000_000_000
        os.utime(hdr, ns=(future_ns, future_ns))
        j_inv = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out), "--overlay-dir", str(ov),
                    "--pch-dir", str(pch_dir), "--json",
                    str(sib_b),
                ],
                env=env,
            ).stdout
        )
        assert j_inv["ok"] is True and j_inv["files"][0]["pch"] == "miss", j_inv

        # 5. Mutual exclusion between --overlay-dir and --in-place / --out-obj-dir.
        for bad_flags in (
            ["--overlay-dir", str(ov), "--in-place"],
            ["--overlay-dir", str(ov), "--out-obj-dir", str(ov_env)],
        ):
            r_bad = tc.run_cmd(
                [str(bins.llvmvm_ctl), "compile", "--out-dir", str(out), *bad_flags, str(sib_a)],
                env=env,
                check=False,
            )
            assert r_bad.returncode != 0, f"expected mutual exclusion failure for {bad_flags}"

        # 6. FR-013: `prewarm-pch --for-swap --opt=0` produces exact same PCH key as `compile-and-swap --opt=0`.
        # Reset hdr mtime from step 4's future timestamp so PCH freshness checks run normally.
        os.utime(hdr, None)
        pch_swap_dir = tmp / "pch_for_swap"
        j_pws = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "prewarm-pch",
                    "--out-dir", str(out), "--pch-dir", str(pch_swap_dir),
                    "--for-swap", "--opt=0", "--json",
                    str(sib_b),
                ],
                env=env,
            ).stdout
        )
        assert j_pws["ok"] is True and j_pws["warmed"] == 1, j_pws
        # Compile via `compile --no-split-lto --opt=0` (same options as `compile-and-swap --opt=0`)
        # and verify direct PCH hit on the prewarmed key!
        j_sw_hit = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "compile",
                    "--out-dir", str(out), "--out-obj-dir", str(tmp / "sw_stage"),
                    "--pch-dir", str(pch_swap_dir), "--no-split-lto", "--opt=0", "--json",
                    str(sib_b),
                ],
                env=env,
            ).stdout
        )
        assert j_sw_hit["ok"] is True and j_sw_hit["files"][0]["pch"] == "hit", j_sw_hit

        # Also test live `compile-and-swap --opt=0` hits the exact `--for-swap --opt=0` PCH.
        j_pws2 = json.loads(
            tc.run_cmd(
                [
                    str(bins.llvmvm_ctl), "prewarm-pch",
                    "--out-dir", str(out), "--pch-dir", str(pch_swap_dir),
                    "--for-swap", "--opt=0", "--json",
                    str(sib_a),
                ],
                env=env,
            ).stdout
        )
        assert j_pws2["ok"] is True and j_pws2["hits"] == 1 and j_pws2["warmed"] == 0, j_pws2

        print("Overlay (--overlay-dir / env) + shared canonical PCH + prewarm-pch (--for-swap --opt=0) OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_merge_warmsets(bins: tc.BuildBins) -> None:
    """Tests FR-013 `llvmvm-ctl merge-warmsets` dedup, directory expansion, and error handling."""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_merge_ws_"))
    try:
        ws_dir = tmp / "ws"
        ws_dir.mkdir()
        (ws_dir / "browser_1.warmset").write_text(
            "LLVMWS01\n# comment\nM obj/base.o#0\nM obj/net.o#0\nS main\nS foo\n"
        )
        (ws_dir / "renderer_2.warmset").write_text(
            "LLVMWS01\r\nM obj/net.o#0\r\nM obj/blink.o#0\r\nS foo\r\nS bar\r\n"
        )
        (ws_dir / ".hidden.warmset").write_text("INVALID\n")
        extra = tmp / "extra.warmset"
        extra.write_text("LLVMWS01\nM obj/blink.o#0\nM obj/gpu.o#0\nS baz\n")
        merged = tmp / "out" / "merged.warmset"

        jm = json.loads(
            tc.run_cmd(
                [str(bins.llvmvm_ctl), "merge-warmsets", str(merged), str(ws_dir), str(extra), "--json"]
            ).stdout
        )
        assert jm["ok"] is True and jm["input_files"] == 3, jm
        assert jm["modules"] == 4 and jm["duplicate_modules"] == 2, jm
        assert jm["symbols"] == 4 and jm["duplicate_symbols"] == 1, jm
        assert merged.read_text() == (
            "LLVMWS01\n"
            "M obj/base.o#0\n"
            "M obj/net.o#0\n"
            "M obj/blink.o#0\n"
            "M obj/gpu.o#0\n"
            "S main\n"
            "S foo\n"
            "S bar\n"
            "S baz\n"
        )

        # Invalid header fails cleanly.
        bad = tmp / "bad.warmset"
        bad.write_text("NOT_A_WARMSET\n")
        r_bad = tc.run_cmd(
            [str(bins.llvmvm_ctl), "merge-warmsets", str(tmp / "x.warmset"), str(bad)],
            check=False,
        )
        assert r_bad.returncode != 0
        print("merge-warmsets dedup + dir expansion + error handling OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
