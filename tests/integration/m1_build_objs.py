#!/usr/bin/env python3
"""M1 Regression: `llvmvm-ctl build-objs` no-link incremental Ninja input builder."""

from __future__ import annotations

import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def find_ninja() -> str | None:
    env_ninja = os.environ.get("LLVMVM_NINJA")
    if env_ninja and Path(env_ninja).is_file():
        return env_ninja
    cand = tc.CHROMIUM_SRC / "third_party/ninja/ninja"
    if cand.is_file():
        return str(cand)
    return shutil.which("ninja")


def ensure_newer_present(path: Path, ref_ns: int) -> None:
    """Ensures `path` mtime is strictly newer than `ref_ns` without setting a future timestamp."""
    while path.stat().st_mtime_ns <= ref_ns:
        time.sleep(0.01)
        os.utime(path, None)


def assert_no_link_or_stray_wrappers(out_dir: Path, step: str, allow_wrapper: bool = False) -> None:
    assert not (out_dir / "LINK_WAS_RUN").exists(), f"[{step}] final LINK rule executed!"
    assert not (out_dir / "my_app").exists(), f"[{step}] final linked binary my_app was created!"
    if not allow_wrapper:
        strays = sorted(p.name for p in out_dir.glob("llvmvm_nolink_*.ninja"))
        assert not strays, f"[{step}] stray temporary ninja wrapper(s) left behind: {strays}"
        tmp_dirs = sorted(p.name for p in out_dir.glob(".llvmvm_tmp_*"))
        assert not tmp_dirs, f"[{step}] stray temporary shadow dir(s) left behind: {tmp_dirs}"


def run_ctl(
    bins: tc.BuildBins,
    args: list[str],
    env: dict[str, str],
    expect_ok: bool = True,
) -> subprocess.CompletedProcess[str]:
    cmd = [str(bins.llvmvm_ctl), "build-objs", *args]
    res = subprocess.run(cmd, env=env, text=True, capture_output=True)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"command failed (rc={res.returncode}): {cmd}\n"
            f"--- stdout ---\n{res.stdout}\n--- stderr ---\n{res.stderr}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(f"expected failure but got rc=0: {cmd}\nstdout={res.stdout}")
    return res


def run_guest(bins: tc.BuildBins, manifest: Path, cache_dir: Path, out_dir: Path, tmp: Path, tag: str) -> str:
    _, _, env = tc.make_session_env(tmp, session_id=f"buildobjs-{tag}")
    res = tc.run_cmd(
        [
            str(bins.llvmvm),
            "run",
            "--tier=1",
            f"--cache-dir={cache_dir}",
            f"--rpath={out_dir}",
            str(manifest),
        ],
        env=env,
    )
    return res.stdout.strip()


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    ninja_bin = find_ninja()
    if not ninja_bin:
        print("SKIP: ninja not found on PATH or CHROMIUM_SRC/third_party/ninja")
        return 0
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_build_objs_"))
    try:
        src_dir = tmp / "src"
        out_dir = tmp / "out"
        cache_dir = tmp / "objcache"
        src_dir.mkdir()
        (out_dir / "obj/app").mkdir(parents=True)
        (out_dir / "obj/stamps").mkdir(parents=True)
        (out_dir / "data").mkdir(parents=True)

        defs_h = src_dir / "defs.h"
        def write_defs(val_a: int, val_b: int) -> None:
            tc.write_text(
                defs_h,
                f"#pragma once\ninline constexpr int kValA = {val_a};\ninline constexpr int kValB = {val_b};\n",
            )

        write_defs(10, 20)

        tc.write_text(
            src_dir / "dep_a.cc",
            '#include "defs.h"\nextern "C" int dep_a() { return kValA; }\n',
        )
        tc.write_text(
            src_dir / "dep_b.cc",
            '#include "defs.h"\nextern "C" int dep_b() { return kValB; }\n',
        )
        tc.write_text(
            src_dir / "untouched.cc",
            'extern "C" int untouched() { return 3; }\n',
        )
        tc.write_text(
            src_dir / "shared.cc",
            'extern "C" __attribute__((visibility("default"))) int shared_fn() { return 80; }\n',
        )
        tc.write_text(
            src_dir / "main.cc",
            r"""#include <cstdio>
extern "C" int dep_a();
extern "C" int dep_b();
extern "C" int untouched();
extern "C" int shared_fn();
int main() {
  std::printf("res=%d\n", dep_a() + dep_b() + untouched() + shared_fn());
  return 0;
}
""",
        )

        gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
        bc_flags = (
            f"{gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
            f"-fwhole-program-vtables -g1 -I../src"
        )
        so_flags = f"{gcc_flag} -std=c++23 -fPIC -O2 -I../src"

        num_stamps = 260  # Exceeds 256-input phony chunk size to exercise multi-chunk wrappers.
        stamp_paths = [f"obj/stamps/s_{i:03d}.stamp" for i in range(num_stamps)]

        tc.write_text(
            out_dir / "build.ninja",
            f"""rule cxx_bc
  command = {tc.CLANGXX} -MMD -MF $out.d {bc_flags} -c $in -o $out
  depfile = $out.d
  deps = gcc

rule alink
  command = rm -f $out && {tc.LLVM_AR} -T -S -r -c -D $out $in

rule solink
  command = {tc.CLANGXX} {so_flags} -shared $in -o $out

rule solink_toc
  command = touch $out

rule stamp
  command = touch $out

rule link
  command = touch LINK_WAS_RUN && exit 99

subninja obj/app/my_app.ninja

build phony/app/my_app: phony ./my_app
build app_alias: phony phony/app/my_app
""",
        )

        sub_lines = [
            "build obj/app/main.o: cxx_bc ../src/main.cc",
            "build obj/app/dep_a.o: cxx_bc ../src/dep_a.cc",
            "build obj/app/dep_b.o: cxx_bc ../src/dep_b.cc",
            "build obj/app/libdep_b.a: alink obj/app/dep_b.o",
            "build obj/app/untouched.o: cxx_bc ../src/untouched.cc",
            "build ./libshared.so: solink ../src/shared.cc",
            "build ./libshared.so.TOC: solink_toc ../src/shared.cc",
            "build data/cfg.stamp: stamp",
            "build data/extra.stamp: stamp",
        ]
        for sp in stamp_paths:
            sub_lines.append(f"build {sp}: stamp")

        # Exercise `$` logical line continuation, thin archive, implicit `.TOC` + 260 stamps,
        # `solibs = ./libshared.so` (so the `.so` itself is built, not just `.TOC`), and `||` order-only deps.
        sub_lines.append(
            "build ./my_app: link obj/app/main.o obj/app/dep_a.o obj/app/libdep_b.a $\n"
            "  obj/app/untouched.o | ./libshared.so.TOC "
            + " ".join(stamp_paths)
            + " || data/cfg.stamp data/extra.stamp"
        )
        sub_lines.append("  solibs = ./libshared.so")
        sub_lines.append("  libs = -lstdc++")
        tc.write_text(out_dir / "obj/app/my_app.ninja", "\n".join(sub_lines) + "\n")

        # Isolated PATH containing `ninja` (without any external wrapper on PATH).
        ninja_only_dir = tmp / "bin"
        ninja_only_dir.mkdir()
        (ninja_only_dir / "ninja").symlink_to(ninja_bin)
        base_env = dict(os.environ)
        base_env["PATH"] = f"{ninja_only_dir}:/usr/bin:/bin"

        custom_manifest = tmp / "custom.llvmvm.manifest"
        default_manifest = out_dir / "my_app-vm.llvmvm.manifest"

        # 1. --dry-run --reindex --json: discovers edge via 2-hop phony alias without building or indexing.
        r1 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "app_alias",
                "--reindex",
                "--manifest", str(custom_manifest),
                "--dry-run",
                "--json",
            ],
            env=base_env,
        )
        j1 = json.loads(r1.stdout)
        assert j1["ok"] is True, j1
        assert j1["dry_run"] is True, j1
        assert j1["reindexed"] is False, j1
        assert j1["link_output"] == "./my_app", j1
        assert j1["link_rule"] == "link", j1
        assert j1["source_ninja"] == "obj/app/my_app.ninja", j1
        assert j1["explicit_inputs"] == 4, j1
        assert j1["implicit_inputs"] == num_stamps + 1, j1
        assert j1["solibs"] == 1, j1
        assert j1["order_only_inputs"] == 2, j1
        assert not (out_dir / "obj/app/main.o").exists()
        assert not (out_dir / "libshared.so").exists()
        assert not (out_dir / "data/cfg.stamp").exists()
        assert not custom_manifest.exists()
        assert_no_link_or_stray_wrappers(out_dir, "step1-dry-run")
        print("1. --dry-run --reindex --json OK (edge discovered, 0 builds, 0 reindex)")

        # 2. --no-order-only (default PATH `ninja` discovery): builds .o/.a/.so/260 stamps, skips `||` deps.
        r2 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "app_alias",
                "--no-order-only",
                "-j4",
                "--json",
            ],
            env=base_env,
        )
        j2 = json.loads(r2.stdout)
        assert j2["ok"] is True and j2["order_only_inputs"] == 0 and j2["reindexed"] is False, j2
        for rel in (
            "obj/app/main.o",
            "obj/app/dep_a.o",
            "obj/app/dep_b.o",
            "obj/app/libdep_b.a",
            "obj/app/untouched.o",
            "libshared.so",
            "libshared.so.TOC",
            stamp_paths[0],
            stamp_paths[-1],
        ):
            assert (out_dir / rel).is_file(), f"[step2] missing expected input: {rel}"
        assert not (out_dir / "data/cfg.stamp").exists(), "[step2] order-only cfg.stamp was built!"
        assert not (out_dir / "data/extra.stamp").exists(), "[step2] order-only extra.stamp was built!"
        assert_no_link_or_stray_wrappers(out_dir, "step2-no-order-only")
        print("2. --no-order-only OK (all primary inputs + solibs + 260 stamps built, 0 order-only)")

        # 3. Full build-objs with order-only deps + --reindex --manifest <custom>, then run guest (V1).
        r3 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "app_alias",
                "--reindex",
                "--manifest", str(custom_manifest),
                "--json",
            ],
            env=base_env,
        )
        j3 = json.loads(r3.stdout)
        assert j3["ok"] is True and j3["order_only_inputs"] == 2 and j3["reindexed"] is True, j3
        assert j3.get("incremental_reindex") is True, j3
        assert j3["manifest_path"] == str(custom_manifest), j3
        assert (out_dir / "data/cfg.stamp").is_file()
        assert (out_dir / "data/extra.stamp").is_file()
        assert custom_manifest.is_file()
        custom_scancache = Path(str(custom_manifest) + ".scancache")
        assert custom_scancache.is_file(), "expected --reindex to invoke llvmvm-index --incremental"
        assert_no_link_or_stray_wrappers(out_dir, "step3-reindex-custom")

        out_v1 = run_guest(bins, custom_manifest, cache_dir, out_dir, tmp, "v1")
        assert out_v1 == "res=113", f"expected res=113, got {out_v1!r}"
        print(f"3. Full build-objs + --reindex OK (order-only built, guest={out_v1})")

        # 4. Header edit without --reindex using `--build-cmd <ninja>` (no placeholders):
        #    only dep_a.o & dep_b.o/libdep_b.a rebuild; untouched.o & libshared.so stay intact;
        #    warm ObjectCache run picks up updated values automatically!
        mt_untouched_before = (out_dir / "obj/app/untouched.o").stat().st_mtime_ns
        mt_shared_before = (out_dir / "libshared.so").stat().st_mtime_ns
        mt_a_before = (out_dir / "obj/app/dep_a.o").stat().st_mtime_ns
        mt_b_before = (out_dir / "obj/app/dep_b.o").stat().st_mtime_ns
        write_defs(100, 200)
        ensure_newer_present(defs_h, max(mt_a_before, mt_b_before))

        r4 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "my_app",
                "--build-cmd", shlex.quote(ninja_bin),
                "--json",
            ],
            env=base_env,
        )
        j4 = json.loads(r4.stdout)
        assert j4["ok"] is True and j4["reindexed"] is False and j4.get("incremental_reindex") is False, j4
        assert (out_dir / "obj/app/dep_a.o").stat().st_mtime_ns > mt_a_before
        assert (out_dir / "obj/app/dep_b.o").stat().st_mtime_ns > mt_b_before
        assert (out_dir / "obj/app/untouched.o").stat().st_mtime_ns == mt_untouched_before
        assert (out_dir / "libshared.so").stat().st_mtime_ns == mt_shared_before
        assert_no_link_or_stray_wrappers(out_dir, "step4-header-edit")

        out_v2 = run_guest(bins, custom_manifest, cache_dir, out_dir, tmp, "v2")
        assert out_v2 == "res=383", f"expected res=383 after header edit, got {out_v2!r}"
        print(f"4. Header edit + --build-cmd (no --reindex) OK (selective rebuild, guest={out_v2})")

        # 5. --build-cmd with {ninja_file}/{targets} placeholders + default --manifest path.
        mt_a_mid = (out_dir / "obj/app/dep_a.o").stat().st_mtime_ns
        tmpl = f"{shlex.quote(ninja_bin)} -f {{ninja_file}} -j 2 {{targets}}"
        r5 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "app_alias",
                "--build-cmd", tmpl,
                "--reindex",
                "--json",
            ],
            env=base_env,
        )
        j5 = json.loads(r5.stdout)
        assert j5["ok"] is True and j5["reindexed"] is True, j5
        assert j5["manifest_path"] == str(default_manifest), j5
        assert default_manifest.is_file()
        assert (out_dir / "obj/app/dep_a.o").stat().st_mtime_ns == mt_a_mid
        assert_no_link_or_stray_wrappers(out_dir, "step5-template-default-manifest")
        out_v2_def = run_guest(bins, default_manifest, cache_dir, out_dir, tmp, "v2-def")
        assert out_v2_def == "res=383", f"expected res=383 on default manifest, got {out_v2_def!r}"
        print("5. --build-cmd placeholders + default manifest OK")

        # 6. --keep-ninja-file -n (text mode): retains wrapper using `subninja build.ninja` and >=2 chunks.
        r6 = run_ctl(
            bins,
            [
                "--out-dir", str(out_dir),
                "--target", "app_alias",
                "--keep-ninja-file",
                "-n",
            ],
            env=base_env,
        )
        assert "skipping 'link'" in r6.stdout, r6.stdout
        wrappers = list(out_dir.glob("llvmvm_nolink_*.ninja"))
        assert len(wrappers) == 1, f"expected 1 kept wrapper, got {wrappers}"
        wtxt = wrappers[0].read_text()
        assert "subninja build.ninja" in wtxt
        assert "include build.ninja" not in wtxt
        assert "_in_0:" in wtxt and "_in_1:" in wtxt, "expected multi-chunk phony targets for >256 inputs"
        wrappers[0].unlink()
        assert_no_link_or_stray_wrappers(out_dir, "step6-keep-wrapper")
        print("6. --keep-ninja-file text mode OK (subninja + chunked phony verified)")

        # 7. --build-cmd= syntax, $LLVMVM_BUILD_CMD / $NINJA precedence, and --full-reindex opt-out.
        log_file = tmp / "wrapper_calls.log"
        def make_wrapper(name: str) -> Path:
            w = tmp / f"wrap_{name}.sh"
            tc.write_text(
                w,
                f"#!/bin/sh\necho {name} >> {shlex.quote(str(log_file))}\n"
                f"exec {shlex.quote(ninja_bin)} \"$@\"\n",
            )
            w.chmod(0o755)
            return w

        w_flag = make_wrapper("flag")
        w_env_cmd = make_wrapper("env_cmd")
        w_env_ninja = make_wrapper("env_ninja")

        # 7a. --build-cmd= overrides $LLVMVM_BUILD_CMD and $NINJA
        env_all = dict(base_env)
        env_all["LLVMVM_BUILD_CMD"] = shlex.quote(str(w_env_cmd))
        env_all["NINJA"] = str(w_env_ninja)
        run_ctl(
            bins,
            ["--out-dir", str(out_dir), "--target", "app_alias", f"--build-cmd={w_flag}", "--json"],
            env=env_all,
        )
        # 7b. $LLVMVM_BUILD_CMD overrides $NINJA when --build-cmd is omitted
        run_ctl(
            bins,
            ["--out-dir", str(out_dir), "--target", "app_alias", "--json"],
            env=env_all,
        )
        # 7c. $NINJA overrides PATH ninja when --build-cmd and $LLVMVM_BUILD_CMD are unset
        env_ninja_only = dict(base_env)
        env_ninja_only.pop("LLVMVM_BUILD_CMD", None)
        env_ninja_only["NINJA"] = str(w_env_ninja)
        run_ctl(
            bins,
            ["--out-dir", str(out_dir), "--target", "app_alias", "--json"],
            env=env_ninja_only,
        )
        calls = log_file.read_text().strip().splitlines()
        assert calls == ["flag", "env_cmd", "env_ninja"], f"unexpected precedence calls: {calls}"

        # 7d. --reindex --full-reindex and standalone --full-reindex omit --incremental (no .scancache)
        for flags in (["--reindex", "--full-reindex"], ["--full-reindex"]):
            if custom_scancache.exists():
                custom_scancache.unlink()
            rf = run_ctl(
                bins,
                [
                    "--out-dir", str(out_dir),
                    "--target", "app_alias",
                    "--manifest", str(custom_manifest),
                    *flags,
                    "--json",
                ],
                env=env_ninja_only,
            )
            jf = json.loads(rf.stdout)
            assert jf["ok"] is True and jf["reindexed"] is True and jf.get("incremental_reindex") is False, jf
            assert not custom_scancache.exists(), f"expected {flags} to skip creating .scancache"
        assert_no_link_or_stray_wrappers(out_dir, "step7-env-and-full-reindex")
        print("7. --build-cmd=, $LLVMVM_BUILD_CMD/$NINJA precedence, and --full-reindex OK")

        # 8. Error paths (missing --target, unknown target, missing build.ninja, failing compile -> no stray wrapper).
        re_missing = run_ctl(bins, ["--out-dir", str(out_dir), "--json"], env=base_env, expect_ok=False)
        je_missing = json.loads(re_missing.stdout)
        assert je_missing["ok"] is False and "--target" in je_missing["error"], je_missing

        re_unknown = run_ctl(
            bins, ["--out-dir", str(out_dir), "--target", "no_such_target", "--json"],
            env=base_env, expect_ok=False,
        )
        je_unknown = json.loads(re_unknown.stdout)
        assert je_unknown["ok"] is False, je_unknown
        assert_no_link_or_stray_wrappers(out_dir, "step7-unknown-target")

        re_nodir = run_ctl(
            bins, ["--out-dir", str(tmp / "missing_out"), "--target", "my_app", "--json"],
            env=base_env, expect_ok=False,
        )
        je_nodir = json.loads(re_nodir.stdout)
        assert je_nodir["ok"] is False, je_nodir

        mt_a_pre_fail = (out_dir / "obj/app/dep_a.o").stat().st_mtime_ns
        tc.write_text(src_dir / "dep_a.cc", "this is intentionally invalid C++ !!!\n")
        ensure_newer_present(src_dir / "dep_a.cc", mt_a_pre_fail)
        re_fail = run_ctl(
            bins, ["--out-dir", str(out_dir), "--target", "my_app", "--json"],
            env=base_env, expect_ok=False,
        )
        je_fail = json.loads(re_fail.stdout)
        assert je_fail["ok"] is False, je_fail
        assert_no_link_or_stray_wrappers(out_dir, "step8-compile-fail")
        print("8. Error paths OK (0 stray wrappers on compile failure)")

        test_auto_regen(bins, ninja_bin, base_env)
        test_skip_host_generators(bins, ninja_bin, base_env)
        test_shadow_cache_and_solink_and_overlay_prune(bins, ninja_bin, base_env)
        test_multi_target_build_objs(bins, ninja_bin, base_env)
        test_lazy_dirty_build_objs(bins, ninja_bin, base_env)
        test_explain_cmd_phase1_restat_and_split(bins, ninja_bin, base_env)
        test_hot_gtest_filter(bins, ninja_bin, base_env)
        test_pch_mode_lazy(bins, ninja_bin, base_env)
        test_symbolize_cli_errors(bins, base_env)

        print("PASS: m1_build_objs (8 builder + 3 auto-regen + 4 skip-host-gen + shadow-cache/solink/overlay + multi-target + lazy-dirty + explain-cmd/restat + hot-gtest-filter + pch-lazy + CLI checks)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_auto_regen(bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]) -> None:
    """Tests automatic build.ninja regeneration before link-edge discovery."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    bc_flags = (
        f"{gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -fsplit-lto-unit "
        f"-fwhole-program-vtables -g1 -I../src"
    )
    py = sys.executable

    # --- 9a. Direct generator rule: delete/add .cc, --dry-run, --no-regen, failing generator ---
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_regen_direct_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        cache = tmp / "objcache"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        count_file = out / "regen_count.txt"
        count_file.write_text("0\n")
        fail_marker = out / "FAIL_GEN"
        build_gen = src / "BUILD.gen"

        tc.write_text(src / "kept.cc", 'extern "C" int kept() { return 10; }\n')
        tc.write_text(src / "deleted.cc", 'extern "C" int extra() { return 5; }\n')
        tc.write_text(
            src / "main.cc",
            '#include <cstdio>\nextern "C" int kept();\nextern "C" int extra();\n'
            'int main() { std::printf("res=%d\\n", kept() + extra()); return 0; }\n',
        )
        tc.write_text(build_gen, "main.cc\nkept.cc\ndeleted.cc\n")

        gen_py = tmp / "gen.py"
        tc.write_text(
            gen_py,
            f"""import pathlib, sys
out = pathlib.Path(".")
cf = out / "regen_count.txt"
n = int(cf.read_text().strip()) + 1
cf.write_text(f"{{n}}\\n")
if (out / "FAIL_GEN").exists():
    sys.stderr.write("simulated generator failure\\n")
    sys.exit(42)
srcs = [s.strip() for s in pathlib.Path("../src/BUILD.gen").read_text().splitlines() if s.strip()]
lines = [
    "rule gen",
    f"  command = {shlex.quote(py)} {shlex.quote(str(gen_py))}",
    "  generator = 1",
    "rule cxx_bc",
    f"  command = {tc.CLANGXX} {bc_flags} -c $in -o $out",
    "rule link",
    "  command = touch LINK_WAS_RUN && exit 99",
    "build build.ninja: gen ../src/BUILD.gen",
]
objs = []
for s in srcs:
    o = f"obj/{{pathlib.Path(s).stem}}.o"
    objs.append(o)
    lines.append(f"build {{o}}: cxx_bc ../src/{{s}}")
lines.append("build ./my_app: link " + " ".join(objs))
lines.append("  libs = -lstdc++")
(out / "build.ninja").write_text("\\n".join(lines) + "\\n")
""",
        )
        tc.run_cmd([py, str(gen_py)], cwd=out)
        assert int(count_file.read_text().strip()) == 1
        ensure_newer_present(out / "build.ninja", build_gen.stat().st_mtime_ns)

        manifest = tmp / "regen.llvmvm.manifest"
        r1 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--reindex", "--manifest", str(manifest), "--json"],
            env=base_env,
        )
        j1 = json.loads(r1.stdout)
        assert j1["ok"] is True and j1["regenerated_ninja"] is False and j1["would_regenerate"] is False, j1
        assert int(count_file.read_text().strip()) == 1
        assert run_guest(bins, manifest, cache, out, tmp, "r1") == "res=15"

        # Modify BUILD.gen: delete deleted.cc from disk and graph, add added.cc.
        mt_ninja = (out / "build.ninja").stat().st_mtime_ns
        (src / "deleted.cc").unlink()
        tc.write_text(src / "added.cc", 'extern "C" int extra() { return 40; }\n')
        tc.write_text(build_gen, "main.cc\nkept.cc\nadded.cc\n")
        ensure_newer_present(build_gen, mt_ninja)

        # --dry-run reports would_regenerate without mutating build.ninja.
        r_dry = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--dry-run", "--json"],
            env=base_env,
        )
        j_dry = json.loads(r_dry.stdout)
        assert j_dry["ok"] is True and j_dry["would_regenerate"] is True and j_dry["regenerated_ninja"] is False, j_dry
        assert int(count_file.read_text().strip()) == 1
        assert not (out / "obj/added.o").exists()

        # --no-regen skips regeneration and fails because stale build.ninja still asks for deleted.cc.
        r_nr = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
            env=base_env,
            expect_ok=False,
        )
        j_nr = json.loads(r_nr.stdout)
        assert j_nr["ok"] is False, j_nr
        assert int(count_file.read_text().strip()) == 1

        # Real run regenerates before parsing link edges, builds added.o, and runs res=50.
        r2 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--reindex", "--manifest", str(manifest), "--json"],
            env=base_env,
        )
        j2 = json.loads(r2.stdout)
        assert j2["ok"] is True and j2["regenerated_ninja"] is True and j2["would_regenerate"] is False, j2
        assert j2["regen_ms"] >= 0.0 and j2["regen_check_ms"] >= 0.0, j2
        assert int(count_file.read_text().strip()) == 2
        assert (out / "obj/added.o").is_file()
        assert_no_link_or_stray_wrappers(out, "regen-direct-r2")
        assert run_guest(bins, manifest, cache, out, tmp, "r2") == "res=50"

        # Subsequent clean run does not regenerate.
        r3 = run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env)
        j3 = json.loads(r3.stdout)
        assert j3["ok"] is True and j3["regenerated_ninja"] is False, j3
        assert int(count_file.read_text().strip()) == 2

        # Failing generator aborts cleanly without invoking build command.
        build_ran = out / "BUILD_RAN"
        sentinel = tmp / "sentinel.sh"
        tc.write_text(sentinel, f"#!/bin/sh\ntouch {shlex.quote(str(build_ran))}\nexit 0\n")
        sentinel.chmod(0o755)
        fail_marker.write_text("1\n")
        mt_ninja2 = (out / "build.ninja").stat().st_mtime_ns
        ensure_newer_present(build_gen, mt_ninja2)
        r_fail = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", f"--build-cmd={sentinel}", "--json"],
            env=base_env,
            expect_ok=False,
        )
        j_fail = json.loads(r_fail.stdout)
        assert j_fail["ok"] is False and "regeneration failed" in j_fail["error"], j_fail
        assert int(count_file.read_text().strip()) == 3
        assert not build_ran.exists(), "build command should not run when regeneration fails!"
        assert_no_link_or_stray_wrappers(out, "regen-direct-fail")
        print("9a. Direct auto-regen OK (delete/add .cc, --dry-run, --no-regen, clean skip, fail abort)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # --- 9b. GN-style phony build.ninja.stamp + depfile (>=1024 entries -> parallel fstatat path) ---
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_regen_gn_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        gni_dir = src / "gni"
        gni_dir.mkdir(parents=True)
        out.mkdir()
        num_gni = 1050
        for i in range(num_gni):
            (gni_dir / f"d_{i:04d}.gni").write_text("")
        extra_gni = src / "extra.gni"
        extra_gni.write_text("# v1\n")
        count_file = out / "regen_count.txt"
        count_file.write_text("0\n")

        gen_gn = tmp / "gen_gn.py"
        tc.write_text(
            gen_gn,
            f"""import pathlib
out = pathlib.Path(".")
cf = out / "regen_count.txt"
cf.write_text(f"{{int(cf.read_text().strip()) + 1}}\\n")
deps = [f"../src/gni/d_{{i:04d}}.gni" for i in range({num_gni})] + ["../src/extra.gni"]
(out / "build.ninja.d").write_text("build.ninja.stamp: " + " ".join(deps) + "\\n")
(out / "build.ninja").write_text(
    "rule gen\\n"
    "  command = {shlex.quote(py)} {shlex.quote(str(gen_gn))}\\n"
    "  generator = 1\\n"
    "rule stamp\\n"
    "  command = touch $out\\n"
    "rule link\\n"
    "  command = touch LINK_WAS_RUN && exit 99\\n"
    "build build.ninja: phony build.ninja.stamp\\n"
    "build build.ninja.stamp: gen\\n"
    "  depfile = build.ninja.d\\n"
    "build obj.stamp: stamp\\n"
    "build ./my_app: link obj.stamp\\n"
)
(out / "build.ninja.stamp").write_text("ok\\n")
""",
        )
        tc.run_cmd([py, str(gen_gn)], cwd=out)
        ensure_newer_present(out / "build.ninja.stamp", extra_gni.stat().st_mtime_ns)

        j1 = json.loads(run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env).stdout)
        assert j1["regenerated_ninja"] is False and int(count_file.read_text().strip()) == 1, j1

        # Modify depfile-only extra.gni at the tail of 1050 deps -> triggers regen.
        mt_stamp = (out / "build.ninja.stamp").stat().st_mtime_ns
        extra_gni.write_text("# v2\n")
        ensure_newer_present(extra_gni, mt_stamp)
        j2 = json.loads(run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env).stdout)
        assert j2["regenerated_ninja"] is True and int(count_file.read_text().strip()) == 2, j2

        # Delete build.ninja.d -> triggers regen and restores depfile.
        (out / "build.ninja.d").unlink()
        j3 = json.loads(run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env).stdout)
        assert j3["regenerated_ninja"] is True and int(count_file.read_text().strip()) == 3, j3
        assert (out / "build.ninja.d").is_file()

        j4 = json.loads(run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env).stdout)
        assert j4["regenerated_ninja"] is False and int(count_file.read_text().strip()) == 3, j4
        assert_no_link_or_stray_wrappers(out, "regen-gn")
        print(f"9b. Stamp+depfile auto-regen OK ({num_gni + 1} deps parallel scan, tail edit, missing depfile)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # --- 9c. Include-file generator rule (CMake-style rules.ninja + implicit CMakeLists.txt) + text mode ---
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_regen_inc_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        src.mkdir()
        out.mkdir()
        cml = src / "CMakeLists.txt"
        cml.write_text("# v1\n")
        count_file = out / "regen_count.txt"
        count_file.write_text("0\n")
        gen_inc = tmp / "gen_inc.py"
        tc.write_text(
            gen_inc,
            """import os, pathlib
out = pathlib.Path(".")
cf = out / "regen_count.txt"
cf.write_text(f"{int(cf.read_text().strip()) + 1}\\n")
os.utime(out / "build.ninja", None)
""",
        )
        tc.write_text(
            out / "rules.ninja",
            f"rule RERUN_GEN\n  command = {shlex.quote(py)} {shlex.quote(str(gen_inc))}\n  generator = 1\n"
            "rule stamp\n  command = touch $out\n"
            "rule link\n  command = touch LINK_WAS_RUN && exit 99\n",
        )
        tc.write_text(
            out / "build.ninja",
            "include rules.ninja\n"
            "build obj.stamp: stamp\n"
            "build ./my_app: link obj.stamp\n"
            "build build.ninja: RERUN_GEN | ../src/CMakeLists.txt\n",
        )
        ensure_newer_present(out / "build.ninja", cml.stat().st_mtime_ns)

        j1 = json.loads(run_ctl(bins, ["--out-dir", str(out), "--target", "my_app", "--json"], env=base_env).stdout)
        assert j1["regenerated_ninja"] is False and int(count_file.read_text().strip()) == 0, j1

        mt_bn = (out / "build.ninja").stat().st_mtime_ns
        cml.write_text("# v2\n")
        ensure_newer_present(cml, mt_bn)
        r_txt = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", f"--build-cmd={shlex.quote(ninja_bin)}"],
            env=base_env,
        )
        assert "(regen in " in r_txt.stdout, r_txt.stdout
        assert int(count_file.read_text().strip()) == 1
        assert_no_link_or_stray_wrappers(out, "regen-include")
        print("9c. Included-rule auto-regen + text-mode output OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_skip_host_generators(bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]) -> None:
    """Tests `build-objs --skip-host-generators` across direct, schema, missing, and 2-level subninja layouts."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    py = sys.executable

    def read_int(p: Path) -> int:
        return int(p.read_text().strip()) if p.exists() else 0

    # --- 10a/10b/10c: Direct link edge in build.ninja ---
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_skip_gen_direct_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        (out / "gen").mkdir(parents=True)

        common_h = src / "common.h"
        schema_txt = src / "schema.txt"
        tc.write_text(common_h, "#pragma once\ninline constexpr int kCommon = 1;\n")
        tc.write_text(schema_txt, "42\n")
        tc.write_text(
            src / "host_gen.cc",
            '#include <cstdio>\n#include <fstream>\n#include "common.h"\n'
            'int main(int argc, char** argv) {\n'
            '  std::ifstream in(argv[1]); int v = 0; in >> v;\n'
            '  std::ofstream out(argv[2]);\n'
            '  out << "#pragma once\\ninline constexpr int kGen = " << (v + kCommon) << ";\\n";\n'
            '  return 0;\n'
            '}\n',
        )
        tc.write_text(
            src / "main.cc",
            '#include "common.h"\n#include "generated.h"\n'
            'extern "C" int entry() { return kCommon + kGen; }\n',
        )

        link_wrapper = tmp / "link_host_gen.py"
        tc.write_text(
            link_wrapper,
            """import pathlib, subprocess, sys
out_bin, count_path, *cmd = sys.argv[1:]
cp = pathlib.Path(count_path)
n = int(cp.read_text().strip()) if cp.exists() else 0
cp.write_text(f"{n + 1}\\n")
subprocess.check_call(cmd + ["-o", out_bin])
""",
        )
        action_wrapper = tmp / "run_host_gen.py"
        tc.write_text(
            action_wrapper,
            """import os, pathlib, subprocess, sys
gen_bin, schema_path, out_hdr, count_path = sys.argv[1:]
cp = pathlib.Path(count_path)
n = int(cp.read_text().strip()) if cp.exists() else 0
cp.write_text(f"{n + 1}\\n")
subprocess.check_call([os.path.join(".", gen_bin), schema_path, out_hdr])
""",
        )
        gen_link_cnt = out / "gen_link_count.txt"
        gen_act_cnt = out / "gen_act_count.txt"

        tc.write_text(
            out / "build.ninja",
            f"rule cxx_host\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -MD -MF $out.d -I../src -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule cxx_target\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -MD -MF $out.d -I../src -Igen -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule link\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(link_wrapper))} $out {shlex.quote(str(gen_link_cnt))} {tc.CLANGXX} {gcc_flag} $in\n"
            f"rule run_gen\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(action_wrapper))} $in $out {shlex.quote(str(gen_act_cnt))}\n"
            f"rule final_link\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"build obj/host_gen.o: cxx_host ../src/host_gen.cc\n"
            f"build ./host_gen: link obj/host_gen.o\n"
            f"  output_dir = .\n"
            f"build gen/generated.h: run_gen ./host_gen ../src/schema.txt\n"
            f"build obj/main.o: cxx_target ../src/main.cc | gen/generated.h\n"
            f"build ./my_app: final_link obj/main.o\n",
        )
        # Note: final_link isn't named "link", so give my_app a real `link` edge after testing?
        # Wait: update build.ninja so my_app itself uses `rule link` (ensuring target is never skipped).
        tc.write_text(
            out / "build.ninja",
            (out / "build.ninja").read_text().replace(
                "build ./my_app: final_link obj/main.o",
                "build ./my_app: link obj/main.o",
            ),
        )

        # Initial build via build-objs --skip-host-generators when host_gen does NOT exist (10c).
        r0 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--skip-host-generators", "--no-regen", "--json"],
            env=base_env,
        )
        j0 = json.loads(r0.stdout)
        assert j0["ok"] is True and j0["skipped_host_generators"] == 0, j0
        assert j0["skipped_host_generator_names"] == [], j0
        assert (out / "host_gen").is_file() and (out / "gen/generated.h").is_file()
        assert read_int(gen_link_cnt) == 1 and read_int(gen_act_cnt) == 1
        assert_no_link_or_stray_wrappers(out, "skip-gen-missing")

        # 10a: Edit shared header common.h while host_gen already exists.
        # With --skip-host-generators, host_gen must NOT relink, yet obj/main.o MUST recompile.
        mt_main_before = (out / "obj/main.o").stat().st_mtime_ns
        mt_gen_before = (out / "host_gen").stat().st_mtime_ns
        tc.write_text(common_h, "#pragma once\ninline constexpr int kCommon = 2;\n")
        ensure_newer_present(common_h, max(mt_main_before, mt_gen_before))

        r_dry = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--skip-host-generators", "--no-regen", "--dry-run", "--json"],
            env=base_env,
        )
        j_dry = json.loads(r_dry.stdout)
        assert j_dry["skipped_host_generators"] == 1 and "host_gen" in j_dry["skipped_host_generator_names"], j_dry
        assert_no_link_or_stray_wrappers(out, "skip-gen-dry")

        r1 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--skip-host-generators", "--no-regen", "--json"],
            env=base_env,
        )
        j1 = json.loads(r1.stdout)
        assert j1["ok"] is True and j1["skipped_host_generators"] == 1, j1
        assert j1["skipped_host_generator_names"] == ["host_gen"], j1
        assert read_int(gen_link_cnt) == 1, "host_gen should NOT have relinked with --skip-host-generators"
        assert (out / "host_gen").stat().st_mtime_ns == mt_gen_before
        assert (out / "obj/main.o").stat().st_mtime_ns > mt_main_before, "obj/main.o should have recompiled"
        assert_no_link_or_stray_wrappers(out, "skip-gen-header")

        # 10b: Edit schema.txt while host_gen exists -> generator binary NOT relinked,
        # yet action STILL runs and regenerates gen/generated.h, and obj/main.o recompiles.
        mt_hdr_before = (out / "gen/generated.h").stat().st_mtime_ns
        mt_main_before2 = (out / "obj/main.o").stat().st_mtime_ns
        tc.write_text(schema_txt, "99\n")
        ensure_newer_present(schema_txt, mt_hdr_before)
        r2 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--skip-host-generators", "--no-regen", "--json"],
            env=base_env,
        )
        j2 = json.loads(r2.stdout)
        assert j2["ok"] is True and j2["skipped_host_generators"] == 1, j2
        assert read_int(gen_link_cnt) == 1, "host_gen should NOT have relinked on schema edit"
        assert read_int(gen_act_cnt) == 2, "generator action MUST still run on schema edit"
        assert "kGen = 100" in (out / "gen/generated.h").read_text(), (out / "gen/generated.h").read_text()
        assert (out / "obj/main.o").stat().st_mtime_ns > mt_main_before2
        assert_no_link_or_stray_wrappers(out, "skip-gen-schema")

        # Without --skip-host-generators, host_gen DOES relink due to edited common.h.
        r3 = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
            env=base_env,
        )
        j3 = json.loads(r3.stdout)
        assert j3["ok"] is True and j3["skipped_host_generators"] == 0, j3
        assert read_int(gen_link_cnt) == 2, "full build-objs should relink host_gen"
        assert_no_link_or_stray_wrappers(out, "skip-gen-full")
        print("10a/b/c. Direct --skip-host-generators OK (header skip, schema action runs, missing builds, full relinks)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    # --- 10d: 2-level subninja layout (build.ninja -> toolchain.ninja -> obj/tools/.../*.ninja) ---
    # Also checks: solink (.so with +x) is never skipped, missing generator still builds,
    # and the requested --target is never skipped even if its binary already exists on disk.
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_skip_gen_nested_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        src.mkdir()
        (out / "obj/tools/sub_gen").mkdir(parents=True)
        (out / "obj/tools/fresh_gen").mkdir(parents=True)
        (out / "obj/app").mkdir(parents=True)
        (out / "gen").mkdir(parents=True)

        hdr = src / "shared.h"
        tc.write_text(hdr, "#pragma once\ninline constexpr int kS = 5;\n")
        tc.write_text(
            src / "sub_gen.cc",
            '#include <fstream>\n#include "shared.h"\n'
            'int main(int argc, char** argv) { std::ofstream(argv[1]) << "#pragma once\\ninline constexpr int kSub = " << kS << ";\\n"; return 0; }\n',
        )
        tc.write_text(
            src / "fresh_gen.cc",
            '#include <fstream>\n#include "shared.h"\n'
            'int main(int argc, char** argv) { std::ofstream(argv[1]) << "#pragma once\\ninline constexpr int kFresh = " << kS << ";\\n"; return 0; }\n',
        )
        tc.write_text(
            src / "libhelper.cc",
            '#include "shared.h"\nextern "C" __attribute__((visibility("default"))) int helper_val() { return kS; }\n',
        )
        tc.write_text(
            src / "main.cc",
            '#include "shared.h"\n#include "sub.h"\n#include "fresh.h"\n'
            'extern "C" int helper_val();\n'
            'int main() { return kS + kSub + kFresh + helper_val(); }\n',
        )

        sub_cnt = out / "sub_link_cnt.txt"
        fresh_cnt = out / "fresh_link_cnt.txt"
        so_cnt = out / "so_link_cnt.txt"
        lw = tmp / "lw.py"
        tc.write_text(
            lw,
            """import pathlib, subprocess, sys
out_bin, cp, *cmd = sys.argv[1:]
p = pathlib.Path(cp)
p.write_text(f"{(int(p.read_text().strip()) if p.exists() else 0) + 1}\\n")
subprocess.check_call(cmd + ["-o", out_bin])
""",
        )
        tc.write_text(
            out / "obj/tools/sub_gen/sub_gen.ninja",
            "build obj/tools/sub_gen/sub_gen.o: cxx ../src/sub_gen.cc\n"
            f"build ./sub_gen: host_link obj/tools/sub_gen/sub_gen.o\n"
            f"  cnt = {shlex.quote(str(sub_cnt))}\n",
        )
        tc.write_text(
            out / "obj/tools/fresh_gen/fresh_gen.ninja",
            "build obj/tools/fresh_gen/fresh_gen.o: cxx ../src/fresh_gen.cc\n"
            f"build ./fresh_gen: host_link obj/tools/fresh_gen/fresh_gen.o\n"
            f"  cnt = {shlex.quote(str(fresh_cnt))}\n",
        )
        tc.write_text(
            out / "obj/app/my_app.ninja",
            "build obj/app/libhelper.o: cxx ../src/libhelper.cc\n"
            f"build ./libhelper.so: app_solink obj/app/libhelper.o\n"
            f"  cnt = {shlex.quote(str(so_cnt))}\n"
            "build gen/sub.h: run_gen ./sub_gen\n"
            "build gen/fresh.h: run_gen ./fresh_gen\n"
            "build obj/app/main.o: cxx ../src/main.cc | gen/sub.h gen/fresh.h\n"
            "build ./my_app: app_link obj/app/main.o | ./libhelper.so\n",
        )
        tc.write_text(
            out / "toolchain.ninja",
            "subninja obj/tools/sub_gen/sub_gen.ninja\n"
            "subninja obj/tools/fresh_gen/fresh_gen.ninja\n"
            "subninja obj/app/my_app.ninja\n",
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -fPIC -O0 -MD -MF $out.d -I../src -Igen -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule host_link\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(lw))} $out $cnt {tc.CLANGXX} {gcc_flag} $in\n"
            f"rule app_solink\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(lw))} $out $cnt {tc.CLANGXX} {gcc_flag} -shared $in\n"
            f"rule run_gen\n"
            f"  command = ./$in $out\n"
            f"rule app_link\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"subninja toolchain.ninja\n",
        )
        # Pre-build ONLY sub_gen and libhelper.so (leave fresh_gen missing).
        tc.run_cmd([ninja_bin, "-C", str(out), "sub_gen", "libhelper.so"])
        assert read_int(sub_cnt) == 1 and read_int(so_cnt) == 1 and read_int(fresh_cnt) == 0
        # Ensure libhelper.so is executable so solink exclusion is actually exercised.
        (out / "libhelper.so").chmod(0o755)

        # Edit shared.h so sub_gen, libhelper.so, fresh_gen, and main.o are all dirty.
        mt_sub_exe = (out / "sub_gen").stat().st_mtime_ns
        mt_so = (out / "libhelper.so").stat().st_mtime_ns
        tc.write_text(hdr, "#pragma once\ninline constexpr int kS = 7;\n")
        ensure_newer_present(hdr, max(mt_sub_exe, mt_so))

        r = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "my_app", "--skip-host-generators", "--no-regen", "--json"],
            env=base_env,
        )
        j = json.loads(r.stdout)
        assert j["ok"] is True, j
        assert j["skipped_host_generators"] == 1 and j["skipped_host_generator_names"] == ["sub_gen"], j
        assert read_int(sub_cnt) == 1, "sub_gen in 2-level subninja should have been skipped"
        assert read_int(fresh_cnt) == 1, "missing fresh_gen must still build"
        assert read_int(so_cnt) == 2, "solink (.so) must NOT be skipped"
        assert (out / "sub_gen").stat().st_mtime_ns == mt_sub_exe
        assert (out / "fresh_gen").is_file() and (out / "obj/app/main.o").is_file()
        assert_no_link_or_stray_wrappers(out, "skip-gen-nested")
        print("10d. 2-level subninja --skip-host-generators OK (skips existing exe, keeps solink & missing exe)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_symbolize_cli_errors(bins: tc.BuildBins, base_env: dict[str, str]) -> None:
    """Quick CLI validation checks for `llvmvm-ctl symbolize` argument parsing."""
    for bad_args, needle in [
        ([], "requires <pid>"),
        (["1234"], "at least one address"),
        (["notapid", "0x1000"], "invalid pid"),
        (["1234", "0xZZZZ"], "invalid address"),
        (["1234", "-5"], "unknown option '-5'"),
        (["1234", "0x"], "invalid address"),
    ]:
        res = subprocess.run(
            [str(bins.llvmvm_ctl), "symbolize", *bad_args],
            env=base_env,
            text=True,
            capture_output=True,
        )
        assert res.returncode != 0, f"expected failure for symbolize {bad_args}"
        assert needle in res.stderr, f"expected {needle!r} in stderr, got: {res.stderr!r}"
    for bad_args, needle in [
        ([], "requires <pid>"),
        (["1234"], "at least one warmset"),
        (["badpid", "a.warmset"], "invalid pid"),
    ]:
        res = subprocess.run(
            [str(bins.llvmvm_ctl), "warmset-preload", *bad_args],
            env=base_env,
            text=True,
            capture_output=True,
        )
        assert res.returncode != 0, f"expected failure for warmset-preload {bad_args}"
        assert needle in res.stderr, f"expected {needle!r} in stderr, got: {res.stderr!r}"
    print("10e. `llvmvm-ctl symbolize` & `warmset-preload` CLI validation OK")


def test_shadow_cache_and_solink_and_overlay_prune(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-006a persistent shadow cache, FR-009a solink .so target, and FR-006b overlay pruning."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    py = sys.executable
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_cache_solink_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        ov = tmp / "overlay"
        src.mkdir()
        (out / "obj/tools/gen_tool").mkdir(parents=True)
        (out / "obj/lib").mkdir(parents=True)
        (out / "gen").mkdir(parents=True)
        ov.mkdir()

        hdr = src / "defs.h"
        tc.write_text(hdr, "#pragma once\ninline constexpr int kV = 1;\n")
        tc.write_text(
            src / "gen.cc",
            '#include <fstream>\n#include "defs.h"\n'
            'int main(int argc, char** argv) { std::ofstream(argv[1]) << "#pragma once\\ninline constexpr int kG = " << kV << ";\\n"; return 0; }\n',
        )
        tc.write_text(
            src / "a.cc",
            '#include "defs.h"\n#include "g.h"\n'
            'extern "C" __attribute__((visibility("default"))) int fn_a() { return kV + kG; }\n',
        )
        tc.write_text(
            src / "b.cc",
            'extern "C" __attribute__((visibility("default"))) int fn_b() { return 7; }\n',
        )

        gen_cnt = out / "gen_link_cnt.txt"
        lw = tmp / "lw.py"
        tc.write_text(
            lw,
            """import pathlib, subprocess, sys
out_bin, cp, *cmd = sys.argv[1:]
p = pathlib.Path(cp)
p.write_text(f"{(int(p.read_text().strip()) if p.exists() else 0) + 1}\\n")
subprocess.check_call(cmd + ["-o", out_bin])
""",
        )
        tc.write_text(
            out / "obj/tools/gen_tool/gen_tool.ninja",
            "build obj/tools/gen_tool/gen.o: cxx ../src/gen.cc\n"
            f"build ./gen_tool: host_link obj/tools/gen_tool/gen.o\n"
            f"  cnt = {shlex.quote(str(gen_cnt))}\n",
        )
        tc.write_text(
            out / "obj/lib/my_lib.ninja",
            "build gen/g.h: run_gen ./gen_tool\n"
            "build obj/lib/a.o: cxx ../src/a.cc | gen/g.h\n"
            "build obj/lib/b.o: cxx ../src/b.cc\n"
            "build ./libmy_lib.so | ./libmy_lib.so.TOC: app_solink obj/lib/a.o obj/lib/b.o\n",
        )
        tc.write_text(
            out / "toolchain.ninja",
            "subninja obj/tools/gen_tool/gen_tool.ninja\n"
            "subninja obj/lib/my_lib.ninja\n",
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -fPIC -O0 -MD -MF $out.d -I../src -Igen -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule host_link\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(lw))} $out $cnt {tc.CLANGXX} {gcc_flag} $in\n"
            f"rule run_gen\n"
            f"  command = ./$in $out\n"
            f"rule app_solink\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"subninja toolchain.ninja\n",
        )

        # Pre-build gen_tool so --skip-host-generators can skip it.
        tc.run_cmd([ninja_bin, "-C", str(out), "gen_tool"])
        assert int(gen_cnt.read_text().strip()) == 1

        # 1. Cold shadow cache + solink .so target passed WITHOUT lib prefix / .so suffix.
        j1 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_lib", "--skip-host-generators", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j1["ok"] is True and j1["link_output"] == "./libmy_lib.so", j1
        assert j1["shadow_cache_hit"] is False and j1["skipped_host_generator_names"] == ["gen_tool"], j1
        assert (out / ".llvmvm_nolink_cache").is_dir()
        assert (out / "obj/lib/a.o").is_file() and (out / "obj/lib/b.o").is_file()
        assert not (out / "libmy_lib.so").exists()
        assert_no_link_or_stray_wrappers(out, "solink-cold")

        # 2. Warm shadow cache hit on repeat invocation (exact same target & flags).
        j2 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_lib", "--skip-host-generators", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j2["ok"] is True and j2["shadow_cache_hit"] is True, j2
        assert j2["skipped_host_generator_names"] == ["gen_tool"], j2

        # 3. Deleting a skipped host generator invalidates the shadow cache and rebuilds it cleanly.
        (out / "gen_tool").unlink()
        j3 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_lib", "--skip-host-generators", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j3["ok"] is True and j3["shadow_cache_hit"] is False, j3
        assert j3["skipped_host_generators"] == 0 and (out / "gen_tool").is_file(), j3
        assert int(gen_cnt.read_text().strip()) == 2

        # 4. Deleting build.ninja invalidation check (touch build.ninja -> cache miss).
        j4 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "libmy_lib.so", "--skip-host-generators", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j4["ok"] is True and j4["shadow_cache_hit"] is False and j4["skipped_host_generators"] == 1, j4
        bn = out / "build.ninja"
        bn_mtime = bn.stat().st_mtime_ns
        ensure_newer_present(bn, bn_mtime)
        j5 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "libmy_lib.so", "--skip-host-generators", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j5["ok"] is True and j5["shadow_cache_hit"] is False, j5

        # 5. Stale overlay pruning: create overlay/obj/lib/a.o and overlay/obj/lib/b.o.
        #    Edit defs.h -> only a.o rebuilds -> overlay a.o is pruned, overlay b.o stays!
        ov_a = ov / "obj/lib/a.o"
        ov_b = ov / "obj/lib/b.o"
        ov_a.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(out / "obj/lib/a.o", ov_a)
        shutil.copy2(out / "obj/lib/b.o", ov_b)
        mt_a = (out / "obj/lib/a.o").stat().st_mtime_ns
        tc.write_text(hdr, "#pragma once\ninline constexpr int kV = 2;\n")
        ensure_newer_present(hdr, mt_a)
        j6 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "libmy_lib.so",
                    "--skip-host-generators",
                    "--overlay-dir", str(ov),
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j6["ok"] is True and j6["shadow_cache_hit"] is True, j6
        assert j6["pruned_overlay_files"] == 1, j6
        assert not ov_a.exists(), "rebuilt a.o should have pruned overlay a.o"
        assert ov_b.is_file(), "untouched b.o should have kept overlay b.o"
        assert_no_link_or_stray_wrappers(out, "solink-overlay-prune")
        print("11. Shadow cache + solink .so + overlay pruning OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_multi_target_build_objs(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-015 multi-target `build-objs --target A --target B` dedup, shadow cache, skip-host-gen, and parallel reindex."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    py = sys.executable
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_multi_target_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        src.mkdir()
        (out / "obj/tools/gen_t").mkdir(parents=True)
        (out / "obj/apps").mkdir(parents=True)
        (out / "gen").mkdir(parents=True)

        tc.write_text(src / "shared.h", "#pragma once\ninline constexpr int kM = 11;\n")
        tc.write_text(
            src / "gen_t.cc",
            '#include <fstream>\nint main(int argc, char** argv) { std::ofstream(argv[1]) << "#pragma once\\ninline constexpr int kG = 2;\\n"; return 0; }\n',
        )
        tc.write_text(src / "common.cc", '#include "shared.h"\n#include "g.h"\nextern "C" int common_fn() { return kM + kG; }\n')
        tc.write_text(src / "app_a.cc", 'extern "C" int common_fn();\nint main() { return common_fn() + 1; }\n')
        tc.write_text(src / "app_b.cc", 'extern "C" int common_fn();\nint main() { return common_fn() + 2; }\n')

        gen_cnt = out / "gen_cnt.txt"
        lw = tmp / "lw.py"
        tc.write_text(
            lw,
            """import pathlib, subprocess, sys
out_bin, cp, *cmd = sys.argv[1:]
p = pathlib.Path(cp)
p.write_text(f"{(int(p.read_text().strip()) if p.exists() else 0) + 1}\\n")
subprocess.check_call(cmd + ["-o", out_bin])
""",
        )
        tc.write_text(
            out / "obj/tools/gen_t/gen_t.ninja",
            "build obj/tools/gen_t/gen_t.o: cxx_host ../src/gen_t.cc\n"
            f"build ./gen_t: host_link obj/tools/gen_t/gen_t.o\n"
            f"  cnt = {shlex.quote(str(gen_cnt))}\n",
        )
        tc.write_text(
            out / "obj/apps/apps.ninja",
            "build gen/g.h: run_gen ./gen_t\n"
            "build obj/apps/common.o: cxx_bc ../src/common.cc | gen/g.h\n"
            "build obj/apps/app_a.o: cxx_bc ../src/app_a.cc\n"
            "build obj/apps/app_b.o: cxx_bc ../src/app_b.cc\n"
            "build ./app_a: link obj/apps/app_a.o obj/apps/common.o\n"
            "  libs = -lstdc++\n"
            "build ./app_b: link obj/apps/app_b.o obj/apps/common.o\n"
            "  libs = -lstdc++\n",
        )
        tc.write_text(
            out / "toolchain.ninja",
            "subninja obj/tools/gen_t/gen_t.ninja\n"
            "subninja obj/apps/apps.ninja\n",
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx_host\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -c $in -o $out\n"
            f"rule cxx_bc\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -fPIC -O2 -flto=thin -I../src -Igen -c $in -o $out\n"
            f"rule host_link\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(lw))} $out $cnt {tc.CLANGXX} {gcc_flag} $in\n"
            f"rule run_gen\n"
            f"  command = ./$in $out\n"
            f"rule link\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"subninja toolchain.ninja\n",
        )

        # Pre-build gen_t AND dummy existing app_a / app_b binaries to confirm neither requested target is skipped!
        tc.run_cmd([ninja_bin, "-C", str(out), "gen_t"])
        (out / "app_a").write_text("existing")
        (out / "app_a").chmod(0o755)
        (out / "app_b").write_text("existing")
        (out / "app_b").chmod(0o755)
        assert int(gen_cnt.read_text().strip()) == 1

        man_a = tmp / "a.llvmvm.manifest"
        man_b = tmp / "b.llvmvm.manifest"

        # Mismatched single --manifest for two targets must fail clearly.
        r_bad = run_ctl(
            bins,
            ["--out-dir", str(out), "--target", "app_a", "--target", "app_b", "--manifest", str(man_a), "--json"],
            env=base_env,
            expect_ok=False,
        )
        assert "once per target" in json.loads(r_bad.stdout)["error"], r_bad.stdout

        # 1. Cold merged build + skip-host-generators + parallel multi-manifest reindex.
        j1 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "app_a",
                    "--target", "app_b",
                    "--target", "app_a",  # duplicate ignored cleanly
                    "--skip-host-generators",
                    "--reindex",
                    "--manifest", str(man_a),
                    "--manifest", str(man_b),
                    "--manifest", str(man_a),
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j1["ok"] is True and j1["targets"] == ["app_a", "app_b"], j1
        assert j1["explicit_inputs"] == 3, f"expected deduped 3 inputs (common, app_a, app_b), got {j1}"
        assert j1["shadow_cache_hit"] is False, j1
        assert j1["skipped_host_generator_names"] == ["gen_t"], j1
        assert man_a.is_file() and man_b.is_file()
        assert len(j1["reindexes"]) == 2 and all(r["ok"] for r in j1["reindexes"]), j1
        assert int(gen_cnt.read_text().strip()) == 1
        assert not (out / "LINK_WAS_RUN").exists()
        assert_no_link_or_stray_wrappers(out, "multi-target-cold")

        # 2. Reversed target order hits the EXACT same cache entry!
        j2 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "app_b",
                    "--target", "app_a",
                    "--skip-host-generators",
                    "--reindex",
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j2["ok"] is True and j2["shadow_cache_hit"] is True, j2
        assert j2["targets"] == ["app_b", "app_a"], j2
        assert Path(j2["reindexes"][0]["manifest_path"]).name == "app_b-vm.llvmvm.manifest", j2
        assert Path(j2["reindexes"][1]["manifest_path"]).name == "app_a-vm.llvmvm.manifest", j2
        assert (out / "app_a-vm.llvmvm.manifest").is_file() and (out / "app_b-vm.llvmvm.manifest").is_file()
        print("12. Multi-target build-objs (dedup, order-independent cache hit, skip-host-gen, parallel reindex) OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_lazy_dirty_build_objs(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-017a `build-objs --lazy-dirty` two-phase codegen, hot/lazy split, TSV output, and full clear."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    py = sys.executable
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_lazy_dirty_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        ov = tmp / "overlay"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        (out / "gen").mkdir(parents=True)
        ov.mkdir()

        hdr = src / "shared.h"
        schema = src / "schema.txt"
        tc.write_text(hdr, "#pragma once\ninline constexpr int kH = 1;\n")
        tc.write_text(schema, "10\n")
        tc.write_text(
            src / "hot.cc",
            '#include "shared.h"\n#include "g.h"\nextern "C" int hot_fn() { return kH + kGen; }\n',
        )
        tc.write_text(
            src / "cold.cc",
            '#include "shared.h"\nextern "C" int cold_fn() { return kH + 100; }\n',
        )
        tc.write_text(
            src / "direct.cc",
            'extern "C" int direct_fn() { return 1; }\n',
        )
        tc.write_text(
            src / "arch_mem.cc",
            '#include "shared.h"\nextern "C" int arch_fn() { return kH + 50; }\n',
        )
        tc.write_text(
            src / "space obj.cc",
            '#include "shared.h"\nextern "C" int space_fn() { return kH + 77; }\n',
        )
        gen_py = tmp / "gen_hdr.py"
        tc.write_text(
            gen_py,
            """import pathlib, sys
inp, out_h, out_cc = sys.argv[1:]
v = int(pathlib.Path(inp).read_text().strip())
pathlib.Path(out_h).write_text(f"#pragma once\\ninline constexpr int kGen = {v};\\n")
pathlib.Path(out_cc).write_text(f'extern "C" int gen_fn() {{ return {v}; }}\\n')
""",
        )
        gen_space_py = tmp / "gen_space.py"
        tc.write_text(
            gen_space_py,
            """import pathlib, sys
inp, out_p = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
out_p.parent.mkdir(parents=True, exist_ok=True)
out_p.write_text(inp.read_text())
""",
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -MD -MF $out.d -I../src -Igen -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule gen_pair\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_py))} $in gen/g.h gen/g.cc\n"
            f"rule copy_data\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_space_py))} $in $out\n"
            f"rule ar_static\n"
            f"  command = ar rcs $out $in\n"
            f"rule link\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"build gen/g.h gen/g.cc: gen_pair ../src/schema.txt\n"
            f"build gen/valid/History$ With$ Space: copy_data ../src/schema.txt\n"
            f"build obj/hot.o: cxx ../src/hot.cc | gen/g.h gen/valid/History$ With$ Space\n"
            f"build obj/cold.o: cxx ../src/cold.cc\n"
            f"build obj/direct.o: cxx ../src/direct.cc\n"
            f"build obj/arch_mem.o: cxx ../src/arch_mem.cc\n"
            f"build obj/space$ obj.o: cxx ../src/space$ obj.cc\n"
            f"build obj/libnonthin.a: ar_static obj/arch_mem.o\n"
            f"build obj/gen.o: cxx gen/g.cc\n"
            f"build ./my_app: link obj/hot.o obj/cold.o obj/direct.o obj/space$ obj.o obj/libnonthin.a obj/gen.o\n",
        )

        # Initial full build-objs creates all objects and generated files.
        j0 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j0["ok"] is True, j0

        ws = tmp / "app.warmset"
        ws.write_text("LLVMWS01\nM obj/hot.o#0\nM obj/space obj.o#0\n")

        mt_hot = (out / "obj/hot.o").stat().st_mtime_ns
        mt_cold = (out / "obj/cold.o").stat().st_mtime_ns
        mt_direct = (out / "obj/direct.o").stat().st_mtime_ns
        mt_arch = (out / "obj/libnonthin.a").stat().st_mtime_ns
        mt_gen = (out / "obj/gen.o").stat().st_mtime_ns
        mt_space_obj = (out / "obj/space obj.o").stat().st_mtime_ns
        mt_hist = (out / "gen/valid/History With Space").stat().st_mtime_ns

        # Edit shared.h (dirties hot.o + cold.o + space obj.o + arch_mem.o/libnonthin.a),
        # schema.txt (dirties gen/g.h, gen/g.cc, gen/valid/History With Space -> gen.o + hot.o),
        # and direct.cc (directly edited -> must promote to D_hot!).
        tc.write_text(hdr, "#pragma once\ninline constexpr int kH = 2;\n")
        tc.write_text(schema, "20\n")
        tc.write_text(src / "direct.cc", 'extern "C" int direct_fn() { return 2; }\n')
        ref = max(mt_hot, mt_cold, mt_direct, mt_arch, mt_gen, mt_space_obj, mt_hist)
        ensure_newer_present(hdr, ref)
        ensure_newer_present(schema, ref)
        ensure_newer_present(src / "direct.cc", ref)

        env_cmd = dict(base_env)
        env_cmd["LLVMVM_BUILD_CMD"] = shlex.quote(ninja_bin)
        j1 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--warmset", str(ws),
                    "--overlay-dir", str(ov),
                    "--no-regen",
                    "--json",
                ],
                env=env_cmd,
            ).stdout
        )
        assert j1["ok"] is True and j1["lazy_dirty"] is True, j1
        assert j1["phase1_codegen_targets"] >= 2, j1
        assert j1["hot_objs"] == 5 and j1["lazy_objs"] == 1, j1
        assert (out / "obj/hot.o").stat().st_mtime_ns > mt_hot
        assert (out / "obj/direct.o").stat().st_mtime_ns > mt_direct
        assert (out / "obj/space obj.o").stat().st_mtime_ns > mt_space_obj, "space-in-path hot obj must rebuild"
        assert (out / "gen/valid/History With Space").stat().st_mtime_ns > mt_hist, "space-in-path codegen output must rebuild"
        assert (out / "obj/libnonthin.a").stat().st_mtime_ns > mt_arch, "non-thin archive must rebuild in D_hot"
        assert (out / "obj/gen.o").stat().st_mtime_ns > mt_gen
        assert (out / "obj/cold.o").stat().st_mtime_ns == mt_cold, "cold.o should have been deferred!"

        out_tsv = out / ".llvmvm_dirty_objs.tsv"
        ov_tsv = ov / ".llvmvm_dirty_objs.tsv"
        assert out_tsv.is_file() and ov_tsv.is_file()
        rows = [ln.split("\t") for ln in out_tsv.read_text().splitlines() if ln.strip()]
        assert len(rows) == 1 and rows[0][0] == "obj/cold.o", rows
        assert rows[0][1] == "../src/cold.cc" and rows[0][2] == str(out.resolve()), rows
        assert int(rows[0][3]) > 0, rows
        assert_no_link_or_stray_wrappers(out, "lazy-dirty")

        # Full build-objs compiles cold.o and clears .llvmvm_dirty_objs.tsv from both out_dir and overlay_dir.
        j2 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--overlay-dir", str(ov),
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j2["ok"] is True and j2["lazy_dirty"] is False, j2
        assert (out / "obj/cold.o").stat().st_mtime_ns > mt_cold
        assert not out_tsv.exists() and not ov_tsv.exists(), "full build-objs must clear dirty TSV"

        # Alternate deps-log bridge (--deps-log / $LLVMVM_NINJA_DEPS_LOG):
        # Move .ninja_deps -> .alt_deps, touch shared.h -> ONLY hot.o/cold.o/arch_mem.o dirty,
        # direct.o stays clean (proves alternate deps log was loaded!), and zero .ninja_deps created.
        ninja_deps = out / ".ninja_deps"
        alt_deps = out / ".alt_deps"
        if ninja_deps.is_file():
            ninja_deps.rename(alt_deps)
            mt_now = max(
                (out / "obj/hot.o").stat().st_mtime_ns,
                (out / "obj/cold.o").stat().st_mtime_ns,
                (out / "obj/direct.o").stat().st_mtime_ns,
            )
            tc.write_text(hdr, "#pragma once\ninline constexpr int kH = 3;\n")
            ensure_newer_present(hdr, mt_now)
            env_dl = dict(base_env)
            env_dl["LLVMVM_NINJA_DEPS_LOG"] = ".alt_deps"
            j3 = json.loads(
                run_ctl(
                    bins,
                    [
                        "--out-dir", str(out),
                        "--target", "my_app",
                        "--lazy-dirty",
                        "--warmset", str(ws),
                        "--no-regen",
                        "--dry-run",
                        "--json",
                    ],
                    env=env_dl,
                ).stdout
            )
            assert j3["ok"] is True and j3["hot_objs"] == 3 and j3["lazy_objs"] == 1, j3
            assert not ninja_deps.exists(), "must not create permanent .ninja_deps in out_dir"
            assert not list(out.glob(".llvmvm_deps_*")), "stray .llvmvm_deps_* dir left behind"
            assert not list(out.glob("llvmvm_exp_*.ninja")), "stray explain wrapper left behind"

            # FR-021: --dry-run --write-dirty-list (without --lazy-dirty) writes sorted dirty
            # .o rel-paths via the same deps-log bridge without running any build command.
            dirty_list = tmp / "pre" / "dirty.lst"
            mt_hot_pre = (out / "obj/hot.o").stat().st_mtime_ns
            env_dl_fail = dict(env_dl)
            env_dl_fail["LLVMVM_BUILD_CMD"] = "false"
            j4 = json.loads(
                run_ctl(
                    bins,
                    [
                        "--out-dir", str(out),
                        "--target", "my_app",
                        "--write-dirty-list", str(dirty_list),
                        "--no-regen",
                        "--dry-run",
                        "--json",
                    ],
                    env=env_dl_fail,
                ).stdout
            )
            assert j4["ok"] is True and j4["lazy_dirty"] is False, j4
            assert j4["dirty_list_path"] == str(dirty_list.resolve()), j4
            assert j4["dirty_list_count"] == 4, j4
            assert dirty_list.read_text().splitlines() == [
                "obj/arch_mem.o",
                "obj/cold.o",
                "obj/hot.o",
                "obj/space obj.o",
            ], dirty_list.read_text()
            assert (out / "obj/hot.o").stat().st_mtime_ns == mt_hot_pre
            assert not ninja_deps.exists(), "must not create permanent .ninja_deps in out_dir"
            assert not list(out.glob(".llvmvm_deps_*")), "stray .llvmvm_deps_* dir left behind"
            assert not list(out.glob("llvmvm_exp_*.ninja")), "stray explain wrapper left behind"
            alt_deps.rename(ninja_deps)

        # Rebuild cleanly, then verify an empty dirty list overwrites any stale file.
        j_clean_build = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j_clean_build["ok"] is True, j_clean_build
        dirty_clean = tmp / "dirty_clean.lst"
        dirty_clean.write_text("obj/stale.o\n")
        j5 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--write-dirty-list", str(dirty_clean),
                    "--no-regen",
                    "--dry-run",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j5["ok"] is True and j5["dirty_list_count"] == 0, j5
        assert dirty_clean.read_text() == "", dirty_clean.read_text()

        print("13. Lazy-dirty two-phase codegen + hot/lazy split + TSV clear + --deps-log + --write-dirty-list OK")

        # 14. FR-022a: Custom --build-cmd that truncates .ninja_log still preserves prior entries.
        trunc_py = tmp / "trunc_build.py"
        tc.write_text(
            trunc_py,
            f"""import pathlib, subprocess, sys
out_dir, ninja_file, targets = sys.argv[1], sys.argv[2], sys.argv[3]
subprocess.check_call([{ninja_bin!r}, "-C", out_dir, "-f", ninja_file, targets])
log_p = pathlib.Path(out_dir) / ".ninja_log"
lines = log_p.read_text().splitlines()
hdr = lines[0] if lines and lines[0].startswith("# ninja log ") else "# ninja log v5"
kept = [ln for ln in lines[1:] if "obj/direct.o" in ln]
log_p.write_text(hdr + "\\n" + "\\n".join(kept) + ("\\n" if kept else ""))
""",
        )
        mt_dir = (out / "obj/direct.o").stat().st_mtime_ns
        tc.write_text(src / "direct.cc", 'extern "C" int direct_fn() { return 42; }\n')
        ensure_newer_present(src / "direct.cc", mt_dir)
        trunc_cmd = (
            f"{shlex.quote(py)} {shlex.quote(str(trunc_py))} "
            "{out_dir} {ninja_file} {targets}"
        )
        j6 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--warmset", str(ws),
                    "--build-cmd", trunc_cmd,
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j6["ok"] is True and j6["hot_objs"] == 1 and j6["lazy_objs"] == 0, j6
        merged_log = (out / ".ninja_log").read_text()
        for expected in ("obj/hot.o", "obj/cold.o", "obj/direct.o", "obj/space obj.o"):
            assert expected in merged_log, f"missing {expected} after .ninja_log auto-merge:\n{merged_log}"
        j7 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--warmset", str(ws),
                    "--no-regen",
                    "--dry-run",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j7["ok"] is True and j7["dirty_objs_total"] == 0, j7
        assert not list(out.glob(".ninja_log.tmp.*")), "stray .ninja_log temp file left behind"
        print("14. Custom --build-cmd .ninja_log truncation auto-merge OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_explain_cmd_phase1_restat_and_split(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-023a: --explain-cmd (1-hop fixed-point Phase 1), restat guard, --phase1-only, and --input-dirty-list."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    py = sys.executable
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_explain_cmd_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        ov = tmp / "overlay"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        (out / "gen/valid").mkdir(parents=True)
        ov.mkdir()

        schema = src / "schema.txt"
        noop_in = src / "noop_in.txt"
        tc.write_text(schema, "1\n")
        tc.write_text(noop_in, "v1\n")
        tc.write_text(
            src / "hot.cc",
            '#include "stage2.h"\nextern "C" int hot_fn() { return kStage2; }\n',
        )
        tc.write_text(
            src / "cold.cc",
            '#include "stage2.h"\nextern "C" int cold_fn() { return kStage2 + 1; }\n',
        )
        tc.write_text(
            src / "noop_user.cc",
            '#include "noop.h"\nextern "C" int noop_fn() { return kNoop; }\n',
        )
        tc.write_text(
            src / "arch_mem.cc",
            '#include "stage2.h"\nextern "C" int arch_fn() { return kStage2 + 2; }\n',
        )
        # Prebuilt non-thin archive outside out/ (emulates compiler runtime archive with no edge).
        prebuilt_dir = tmp / "prebuilt"
        prebuilt_dir.mkdir()
        (prebuilt_dir / "libext_rt.a").write_bytes(b"!<arch>\n")
        gen_s1 = tmp / "gen_s1.py"
        tc.write_text(
            gen_s1,
            "import pathlib, sys\npathlib.Path(sys.argv[2]).write_text(pathlib.Path(sys.argv[1]).read_text())\n",
        )
        gen_s2 = tmp / "gen_s2.py"
        tc.write_text(
            gen_s2,
            "import pathlib, sys\nv = int(pathlib.Path(sys.argv[1]).read_text().strip())\n"
            "pathlib.Path(sys.argv[2]).write_text(f'#pragma once\\ninline constexpr int kStage2 = {v};\\n')\n",
        )
        gen_noop = tmp / "gen_noop.py"
        tc.write_text(
            gen_noop,
            "import pathlib, sys\npathlib.Path(sys.argv[2]).write_text('#pragma once\\ninline constexpr int kNoop = 7;\\n')\n",
        )
        gen_sp = tmp / "gen_sp.py"
        tc.write_text(
            gen_sp,
            "import pathlib, sys\np = pathlib.Path(sys.argv[2]); p.parent.mkdir(parents=True, exist_ok=True)\n"
            "p.write_text(pathlib.Path(sys.argv[1]).read_text())\n",
        )
        mock_explain = tmp / "mock_explain.py"
        tc.write_text(
            mock_explain,
            """import pathlib, sys
out_dir = pathlib.Path(sys.argv[1])
explain_file = pathlib.Path(sys.argv[2])
def mt(rel):
    p = out_dir / rel
    return p.stat().st_mtime_ns if p.exists() else -1
lines = []
edges = [
    ("gen/stage1.txt", "../src/schema.txt", "deps for {o} dirty: {i}"),
    ("gen/valid/Data Space.txt", "../src/schema.txt", "deps for {o} missing-inputs: {i}"),
    ("gen/noop.h", "../src/noop_in.txt", "output {o} older than most recent input {i}"),
    ("gen/stage2.h", "gen/stage1.txt", "deps for {o} dirty: {i}"),
    ("obj/hot.o", "gen/stage2.h", "deps for {o} dirty: {i}"),
    ("obj/cold.o", "gen/stage2.h", "deps for {o} dirty: {i}"),
    ("obj/arch_mem.o", "gen/stage2.h", "deps for {o} dirty: {i}"),
    ("obj/noop_user.o", "gen/noop.h", "deps for {o} dirty: {i}"),
    ("obj/libextra.rlib", "gen/stage2.h", "deps for {o} dirty: {i}"),
]
for o, i, fmt in edges:
    mo, mi = mt(o), mt(i)
    if mo < 0:
        lines.append(f"output {o} doesn't exist")
    elif mi > mo:
        lines.append(fmt.format(o=o, i=i))
explain_file.write_text("\\n".join(lines) + ("\\n" if lines else ""))
""",
        )
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -MD -MF $out.d -I../src -Igen -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule gs1\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_s1))} $in $out\n"
            f"rule gs2\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_s2))} $in $out\n"
            f"rule gnoop\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_noop))} $in $out\n"
            f"rule gsp\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_sp))} $in $out\n"
            f"rule ar_static\n"
            f"  command = ar rcs $out $in\n"
            f"rule mk_rlib\n"
            f"  command = {shlex.quote(py)} {shlex.quote(str(gen_s1))} $in $out\n"
            f"rule link\n"
            f"  command = touch LINK_WAS_RUN && exit 99\n"
            f"build gen/stage1.txt: gs1 ../src/schema.txt\n"
            f"build gen/valid/Data$ Space.txt: gsp ../src/schema.txt\n"
            f"build gen/noop.h: gnoop ../src/noop_in.txt\n"
            f"build gen/stage2.h: gs2 gen/stage1.txt\n"
            f"build obj/hot.o: cxx ../src/hot.cc | gen/stage2.h gen/valid/Data$ Space.txt\n"
            f"build obj/cold.o: cxx ../src/cold.cc | gen/stage2.h\n"
            f"build obj/noop_user.o: cxx ../src/noop_user.cc | gen/noop.h\n"
            f"build obj/arch_mem.o: cxx ../src/arch_mem.cc | gen/stage2.h\n"
            f"build obj/libnonthin.a: ar_static obj/arch_mem.o\n"
            f"build obj/libextra.rlib: mk_rlib gen/stage2.h\n"
            f"build ./my_app: link obj/hot.o obj/cold.o obj/noop_user.o obj/libnonthin.a obj/libextra.rlib ../prebuilt/libext_rt.a\n",
        )

        # Initial full build, then delete .ninja_log to emulate a runner without Ninja logs.
        j0 = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j0["ok"] is True, j0
        ninja_log = out / ".ninja_log"
        if ninja_log.exists():
            ninja_log.unlink()

        ws = tmp / "app.warmset"
        ws.write_text("LLVMWS01\nM obj/hot.o#0\n")
        dirty_list = tmp / "dirty.lst"

        mt_hot = (out / "obj/hot.o").stat().st_mtime_ns
        mt_cold = (out / "obj/cold.o").stat().st_mtime_ns
        mt_noop_h = (out / "gen/noop.h").stat().st_mtime_ns
        mt_noop_o = (out / "obj/noop_user.o").stat().st_mtime_ns
        mt_arch = (out / "obj/libnonthin.a").stat().st_mtime_ns
        mt_rlib = (out / "obj/libextra.rlib").stat().st_mtime_ns
        mt_data = (out / "gen/valid/Data Space.txt").stat().st_mtime_ns
        ref = max(mt_hot, mt_cold, mt_noop_h, mt_noop_o, mt_arch, mt_rlib, mt_data)

        tc.write_text(schema, "2\n")
        tc.write_text(noop_in, "v2-same-output\n")
        ensure_newer_present(schema, ref)
        ensure_newer_present(noop_in, ref)

        explain_cmd = (
            f"{shlex.quote(py)} {shlex.quote(str(mock_explain))} {{out_dir}} {{explain_file}}"
        )
        # Step 1: --lazy-dirty --phase1-only --write-dirty-list with 1-hop --explain-cmd.
        j1 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--phase1-only",
                    "--explain-cmd", explain_cmd,
                    "--write-dirty-list", str(dirty_list),
                    "--no-regen",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j1["ok"] is True and j1["phase1_only"] is True, j1
        assert j1["phase1_iters"] == 2, j1
        assert j1["restat_unchanged_targets"] == 1, j1
        assert (out / "gen/noop.h").stat().st_mtime_ns == mt_noop_h, "restat guard must restore mtime"
        assert (out / "gen/valid/Data Space.txt").stat().st_mtime_ns > mt_data
        assert (out / "obj/hot.o").stat().st_mtime_ns == mt_hot, "phase1-only must not build .o"
        assert (out / "obj/libextra.rlib").stat().st_mtime_ns == mt_rlib, "phase1-only must not build .rlib"
        assert dirty_list.read_text().splitlines() == [
            "obj/arch_mem.o",
            "obj/cold.o",
            "obj/hot.o",
            "# extra-hot: obj/libextra.rlib",
        ], dirty_list.read_text()

        # Step 2: --lazy-dirty --input-dirty-list skips explain completely and detects non-thin .a + .rlib.
        env_no_exp = dict(base_env)
        env_no_exp["LLVMVM_EXPLAIN_CMD"] = "false"
        j2 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--input-dirty-list", str(dirty_list),
                    "--warmset", str(ws),
                    "--overlay-dir", str(ov),
                    "--no-regen",
                    "--json",
                ],
                env=env_no_exp,
            ).stdout
        )
        assert j2["ok"] is True and j2["hot_objs"] == 2 and j2["lazy_objs"] == 1, j2
        for k in ("p1_explain_ms", "p1_build_ms", "split_archive_ms", "split_source_ms", "split_warmset_ms"):
            assert k in j2 and j2[k] >= 0.0, (k, j2)
        nta_files = list((out / ".llvmvm_nolink_cache").rglob("non_thin_archives.tsv"))
        assert nta_files, "expected cached non_thin_archives.tsv"
        nta_txt = nta_files[0].read_text()
        assert "obj/libnonthin.a" in nta_txt, nta_txt
        assert "libext_rt.a" not in nta_txt, f"external prebuilt .a must be skipped: {nta_txt}"
        assert (out / "obj/hot.o").stat().st_mtime_ns > mt_hot
        assert (out / "obj/libnonthin.a").stat().st_mtime_ns > mt_arch, "non-thin .a must rebuild via wrapper scan"
        assert (out / "obj/libextra.rlib").stat().st_mtime_ns > mt_rlib, "# extra-hot .rlib must rebuild in Phase 2"
        assert (out / "obj/cold.o").stat().st_mtime_ns == mt_cold
        assert (out / "obj/noop_user.o").stat().st_mtime_ns == mt_noop_o
        assert_no_link_or_stray_wrappers(out, "explain-cmd")

        # Step 3: Clean tree with empty 0-byte explain file succeeds cleanly.
        ensure_newer_present(out / "gen/noop.h", noop_in.stat().st_mtime_ns)
        j_full = json.loads(
            run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"],
                env=base_env,
            ).stdout
        )
        assert j_full["ok"] is True, j_full
        j3 = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--explain-cmd", explain_cmd,
                    "--no-regen",
                    "--dry-run",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j3["ok"] is True and j3["dirty_objs_total"] == 0, j3

        # Step 4: FR-026 --lazy-threshold promotes all dirty objs when <= N, splits when > N.
        # Note: j2 left obj/cold.o deferred in .llvmvm_dirty_objs.tsv; dirty stage1/2 again.
        mt_cold2 = (out / "obj/cold.o").stat().st_mtime_ns
        mt_hot2 = (out / "obj/hot.o").stat().st_mtime_ns
        tc.write_text(schema, "3\n")
        ensure_newer_present(schema, max(mt_cold2, mt_hot2))
        j4_below = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--lazy-threshold", "2",
                    "--explain-cmd", explain_cmd,
                    "--warmset", str(ws),
                    "--no-regen",
                    "--dry-run",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j4_below["ok"] is True and j4_below["lazy_threshold_promoted"] is False, j4_below

        j4_split = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--lazy-threshold", "2",
                    "--input-dirty-list", str(dirty_list),
                    "--warmset", str(ws),
                    "--no-regen",
                    "--dry-run",
                    "--json",
                ],
                env=base_env,
            ).stdout
        )
        assert j4_split["ok"] is True and j4_split["lazy_threshold_promoted"] is False, j4_split
        assert j4_split["hot_objs"] == 2 and j4_split["lazy_objs"] == 1, j4_split

        # Pre-seed a stale TSV and verify --lazy-threshold >= dirty_objs promotes all & clears TSV.
        stale_tsv = out / ".llvmvm_dirty_objs.tsv"
        stale_tsv.write_text("obj/cold.o\t../src/cold.cc\t" + str(out.resolve()) + "\t1\n")
        env_lt = dict(base_env)
        env_lt["LLVMVM_LAZY_THRESHOLD"] = "3"
        j4_prom = json.loads(
            run_ctl(
                bins,
                [
                    "--out-dir", str(out),
                    "--target", "my_app",
                    "--lazy-dirty",
                    "--input-dirty-list", str(dirty_list),
                    "--warmset", str(ws),
                    "--overlay-dir", str(ov),
                    "--no-regen",
                    "--json",
                ],
                env=env_lt,
            ).stdout
        )
        assert j4_prom["ok"] is True and j4_prom["lazy_threshold_promoted"] is True, j4_prom
        assert j4_prom["hot_objs"] == 3 and j4_prom["lazy_objs"] == 0, j4_prom
        assert not stale_tsv.exists(), "promoted build must clear stale .llvmvm_dirty_objs.tsv"
        assert (out / "obj/cold.o").stat().st_mtime_ns > mt_cold2

        print("15. FR-023a --explain-cmd fixed-point Phase 1 + restat guard + --phase1-only + --input-dirty-list + FR-026 --lazy-threshold OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_pch_mode_lazy(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-023b `llvmvm-ctl compile --pch-mode=lazy` and LLVMVM_PCH_MODE."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_pch_lazy_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        ov = tmp / "overlay"
        pch_dir = tmp / "pch"
        src.mkdir()
        (out / "obj").mkdir(parents=True)
        ov.mkdir()
        pch_dir.mkdir()

        tc.write_text(src / "hdr.h", "#pragma once\ninline int base_val() { return 11; }\n")
        tu1 = src / "tu1.cc"
        tu2 = src / "tu2.cc"
        tc.write_text(tu1, '#include "hdr.h"\n#include <cstddef>\nextern "C" int f1() { return base_val() + static_cast<int>(sizeof(std::size_t) > 0); }\n')
        tc.write_text(tu2, '#include "hdr.h"\n#include <cstdint>\nextern "C" int f2() { return base_val() + static_cast<int>(sizeof(uint32_t)); }\n')
        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -I../src -c $in -o $out\n"
            f"build obj/tu1.o: cxx ../src/tu1.cc\n"
            f"build obj/tu2.o: cxx ../src/tu2.cc\n",
        )
        tc.run_cmd([ninja_bin, "-C", str(out), "obj/tu1.o", "obj/tu2.o"])

        def run_compile(tu: Path, extra_args: list[str], env: dict[str, str], expect_ok: bool = True):
            r = subprocess.run(
                [
                    str(bins.llvmvm_ctl),
                    "compile",
                    "--out-dir", str(out),
                    "--local",
                    "--overlay-dir", str(ov),
                    "--pch-dir", str(pch_dir),
                    "--json",
                    *extra_args,
                    str(tu),
                ],
                env=env,
                capture_output=True,
                text=True,
                check=False,
            )
            if expect_ok:
                assert r.returncode == 0, f"compile failed: stdout={r.stdout}\nstderr={r.stderr}"
                return json.loads(r.stdout)
            assert r.returncode != 0, f"expected failure: stdout={r.stdout}"
            return None

        # Touch 1: lazy-skip, zero .pch files created, .seen marker created.
        c1 = run_compile(tu1, ["--pch-mode=lazy"], base_env)
        assert c1["files"][0]["pch"] == "lazy-skip", c1
        assert not list(pch_dir.glob("*.pch")), "touch 1 must not emit .pch"
        assert len(list(pch_dir.glob("*.seen"))) == 1

        # Touch 2: emits and populates .pch.
        c2 = run_compile(tu1, ["--pch-mode=lazy"], base_env)
        assert c2["files"][0]["pch"] == "miss", c2
        assert len(list(pch_dir.glob("*.pch"))) == 1

        # Touch 3: reuses .pch.
        c3 = run_compile(tu1, ["--pch-mode=lazy"], base_env)
        assert c3["files"][0]["pch"] == "hit", c3

        # LLVMVM_PCH_MODE=lazy applies to a distinct preamble without explicit flag.
        env_lazy = dict(base_env)
        env_lazy["LLVMVM_PCH_MODE"] = "lazy"
        c4 = run_compile(tu2, [], env_lazy)
        assert c4["files"][0]["pch"] == "lazy-skip", c4
        assert len(list(pch_dir.glob("*.pch"))) == 1

        # Invalid mode rejected cleanly.
        run_compile(tu1, ["--pch-mode=bogus"], base_env, expect_ok=False)
        print("16. FR-023b --pch-mode=lazy + LLVMVM_PCH_MODE + invalid mode OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_hot_gtest_filter(
    bins: tc.BuildBins, ninja_bin: str, base_env: dict[str, str]
) -> None:
    """Tests FR-029 --hot-gtest-filter / --hot-pattern filter-aware lazy test-object promotion."""
    gcc_flag = f"--gcc-install-dir={tc.GCC_INSTALL_DIR}" if tc.GCC_INSTALL_DIR else ""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_hot_gtest_"))
    try:
        src = tmp / "src"
        out = tmp / "out"
        src.mkdir()
        (out / "obj/test_support_ui").mkdir(parents=True)

        tc.write_text(src / "common.h", "#pragma once\nint common_val();\n")
        tc.write_text(src / "prod.cc", '#include "common.h"\nint common_val() { return 1; }\n')
        tc.write_text(src / "harness.cc", '#include "common.h"\nint harness_val() { return common_val(); }\n')
        tc.write_text(src / "alpha_unittest.cc", '#include "common.h"\nint alpha_val() { return common_val(); }\n')
        tc.write_text(src / "beta_browsertest.cc", '#include "common.h"\nint beta_val() { return common_val(); }\n')
        tc.write_text(src / "gamma_test.cc", '#include "common.h"\nint gamma_val() { return common_val(); }\n')
        tc.write_text(src / "in_process_browser_test.cc", '#include "common.h"\nint support_val() { return common_val(); }\n')
        tc.write_text(src / "main.cc", 'extern int common_val();\nint main() { return common_val() - 1; }\n')

        tc.write_text(
            out / "build.ninja",
            f"rule cxx\n"
            f"  command = {tc.CLANGXX} {gcc_flag} -std=c++23 -O0 -I../src -MD -MF $out.d -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"rule link\n"
            f"  command = {tc.CLANGXX} {gcc_flag} $in -o $out\n"
            f"build obj/prod.o: cxx ../src/prod.cc\n"
            f"build obj/harness.o: cxx ../src/harness.cc\n"
            f"build obj/alpha_unittest.o: cxx ../src/alpha_unittest.cc\n"
            f"build obj/beta_browsertest.o: cxx ../src/beta_browsertest.cc\n"
            f"build obj/gamma_test.o: cxx ../src/gamma_test.cc\n"
            f"build obj/test_support_ui/in_process_browser_test.o: cxx ../src/in_process_browser_test.cc\n"
            f"build obj/main.o: cxx ../src/main.cc\n"
            f"build my_app: link obj/prod.o obj/harness.o obj/alpha_unittest.o obj/beta_browsertest.o obj/gamma_test.o obj/test_support_ui/in_process_browser_test.o obj/main.o\n",
        )

        # Clean initial build of objects (no link).
        r0 = run_ctl(
            bins, ["--out-dir", str(out), "--target", "my_app", "--no-regen", "--json"], env=base_env
        )
        assert json.loads(r0.stdout)["ok"] is True

        def dirty_header() -> dict[str, int]:
            objs = [
                "obj/prod.o",
                "obj/harness.o",
                "obj/alpha_unittest.o",
                "obj/beta_browsertest.o",
                "obj/gamma_test.o",
                "obj/test_support_ui/in_process_browser_test.o",
            ]
            mtimes = {o: (out / o).stat().st_mtime_ns for o in objs}
            tc.write_text(
                src / "common.h",
                f"#pragma once\n// bump {time.time_ns()}\nint common_val();\n",
            )
            ensure_newer_present(src / "common.h", max(mtimes.values()))
            return mtimes

        def run_lazy(extra: list[str], env: dict[str, str] | None = None) -> dict:
            r = run_ctl(
                bins,
                ["--out-dir", str(out), "--target", "my_app", "--lazy-dirty", "--no-regen", "--json"]
                + extra,
                env=env or base_env,
            )
            return json.loads(r.stdout)

        # 1. Acceptance test: --lazy-threshold 100 --hot-gtest-filter 'AlphaTest.*'
        #    using --phase1-only / --input-dirty-list round-trip.
        dirty_list = tmp / "dirty_fr029.lst"
        dirty_header()
        j_p1 = run_lazy(["--phase1-only", "--write-dirty-list", str(dirty_list)])
        assert j_p1["ok"] is True and j_p1["phase1_only"] is True, j_p1
        assert len(dirty_list.read_text().splitlines()) == 6, dirty_list.read_text()

        # Restrict dirty list to the 5 acceptance objects first.
        five_list = tmp / "five.lst"
        five_list.write_text(
            "\n".join([
                "obj/alpha_unittest.o",
                "obj/beta_browsertest.o",
                "obj/gamma_test.o",
                "obj/harness.o",
                "obj/prod.o",
            ]) + "\n"
        )
        tsv = out / ".llvmvm_dirty_objs.tsv"
        mt1 = {
            o: (out / o).stat().st_mtime_ns
            for o in (
                "obj/prod.o",
                "obj/harness.o",
                "obj/alpha_unittest.o",
                "obj/beta_browsertest.o",
                "obj/gamma_test.o",
            )
        }
        j1 = run_lazy([
            "--input-dirty-list", str(five_list),
            "--lazy-threshold", "100",
            "--hot-gtest-filter", "AlphaTest.*",
        ])
        assert j1["ok"] is True, j1
        assert j1["lazy_threshold_promoted"] is True, j1
        assert j1["hot_objs"] == 3 and j1["lazy_objs"] == 2, j1
        assert j1["hot_filter_promoted"] == 1 and j1["deferred_test_objs"] == 2, j1
        assert (out / "obj/prod.o").stat().st_mtime_ns > mt1["obj/prod.o"]
        assert (out / "obj/harness.o").stat().st_mtime_ns > mt1["obj/harness.o"]
        assert (out / "obj/alpha_unittest.o").stat().st_mtime_ns > mt1["obj/alpha_unittest.o"]
        assert (out / "obj/beta_browsertest.o").stat().st_mtime_ns == mt1["obj/beta_browsertest.o"]
        assert (out / "obj/gamma_test.o").stat().st_mtime_ns == mt1["obj/gamma_test.o"]
        deferred_objs = {line.split("\t")[0] for line in tsv.read_text().splitlines() if line}
        assert deferred_objs == {"obj/beta_browsertest.o", "obj/gamma_test.o"}, deferred_objs

        # 2. --hot-pattern promotes test_support_ui/in_process_browser_test.o even though
        #    it ends in _test.o (matches isTestRegistrationPath).
        six_list = tmp / "six.lst"
        six_list.write_text(
            "\n".join([
                "obj/alpha_unittest.o",
                "obj/beta_browsertest.o",
                "obj/gamma_test.o",
                "obj/harness.o",
                "obj/prod.o",
                "obj/test_support_ui/in_process_browser_test.o",
            ]) + "\n"
        )
        j2 = run_lazy([
            "--input-dirty-list", str(six_list),
            "--lazy-threshold", "100",
            "--hot-gtest-filter", "AlphaTest.*",
            "--hot-pattern", "*/test_support*/*",
            "--dry-run",
        ])
        assert j2["ok"] is True, j2
        assert j2["hot_objs"] == 4 and j2["lazy_objs"] == 2, j2
        assert j2["hot_filter_promoted"] == 2 and j2["deferred_test_objs"] == 2, j2

        # 3. Repeatable --hot-gtest-filter + negative exclusions (whole-suite vs single-case).
        j3 = run_lazy([
            "--input-dirty-list", str(six_list),
            "--lazy-threshold", "100",
            "--hot-gtest-filter", "AlphaTest.*-AlphaTest.Disabled",
            "--hot-gtest-filter", "BetaTest.*:GammaTest.*-GammaTest.*",
            "--dry-run",
        ])
        assert j3["ok"] is True, j3
        assert j3["hot_objs"] == 4 and j3["lazy_objs"] == 2, j3
        assert j3["hot_filter_promoted"] == 2 and j3["deferred_test_objs"] == 2, j3

        # 4. Env vars LLVMVM_HOT_GTEST_FILTER and LLVMVM_HOT_PATTERN.
        env_hgf = dict(base_env)
        env_hgf["LLVMVM_HOT_GTEST_FILTER"] = "AlphaTest.*"
        env_hgf["LLVMVM_HOT_PATTERN"] = "*/test_support*/*,gamma_test.o"
        j4 = run_lazy([
            "--input-dirty-list", str(six_list),
            "--lazy-threshold", "100",
            "--dry-run",
        ], env=env_hgf)
        assert j4["ok"] is True, j4
        assert j4["hot_objs"] == 5 and j4["lazy_objs"] == 1, j4
        assert j4["hot_filter_promoted"] == 3 and j4["deferred_test_objs"] == 1, j4

        # 5. Without --hot-gtest-filter, FR-026 semantics are unchanged (all 6 promoted).
        j5 = run_lazy([
            "--input-dirty-list", str(six_list),
            "--lazy-threshold", "100",
            "--dry-run",
        ])
        assert j5["ok"] is True, j5
        assert j5["lazy_threshold_promoted"] is True, j5
        assert j5["hot_objs"] == 6 and j5["lazy_objs"] == 0, j5
        assert j5["hot_filter_promoted"] == 0 and j5["deferred_test_objs"] == 0, j5

        print("17. FR-029 --hot-gtest-filter / --hot-pattern + env vars + round-trip OK")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
