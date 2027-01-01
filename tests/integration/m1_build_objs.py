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

        print("PASS: m1_build_objs (all 8 no-link incremental Ninja builder scenarios verified)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
