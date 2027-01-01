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

        print("PASS: m1_build_objs (all 8 builder scenarios + 3 auto-regen scenarios verified)")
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


if __name__ == "__main__":
    raise SystemExit(main())
