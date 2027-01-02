#!/usr/bin/env python3
"""M3 Regression: FR-021 build-overlapped warmset preload (--exclude-dirty + --reload-manifest)."""

from __future__ import annotations

import json
import os
import shlex
import shutil
import socket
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
    raise TimeoutError(f"timed out waiting for socket {sock_path}")


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def main() -> int:
    ninja = find_ninja()
    if not ninja:
        print("SKIP: ninja not found on PATH or LLVMVM_NINJA")
        return 0

    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_overlapped_preload_"))
    zproc: subprocess.Popen | None = None
    zproc2: subprocess.Popen | None = None
    dirty_obj_path: Path | None = None
    try:
        src_dir = tmp / "src"
        out_dir = tmp / "out"
        cache_dir = tmp / "objcache"
        src_dir.mkdir(parents=True)
        (out_dir / "obj").mkdir(parents=True)

        def write_shared_h(tag: int, add_pad: bool, add_bonus: bool) -> None:
            p = src_dir / "shared.h"
            prev_ns = p.stat().st_mtime_ns if p.exists() else 0
            pad_field = "  int pad;\n" if add_pad else ""
            bonus_decl = 'extern "C" int dirty_bonus_v2(const Payload& p);\n' if add_bonus else ""
            tc.write_text(
                p,
                f"#pragma once\n"
                f"#define TAG {tag}\n"
                f"#define ADD_BONUS {1 if add_bonus else 0}\n"
                f"struct Payload {{\n"
                f"  int a;\n"
                f"{pad_field}"
                f"  int b;\n"
                f"}};\n"
                f"{bonus_decl}",
            )
            if prev_ns > 0:
                ensure_newer_present(p, prev_ns)

        def write_main_cc(add_bonus: bool) -> None:
            p = src_dir / "main.cc"
            prev_ns = p.stat().st_mtime_ns if p.exists() else 0
            init_p = "Payload p{10, 999, 25};" if add_bonus else "Payload p{10, 25};"
            bonus_expr = "dirty_bonus_v2(p)" if add_bonus else "0"
            tc.write_text(
                p,
                f'#include <cstdio>\n'
                f'#include <unistd.h>\n'
                f'#include "shared.h"\n'
                f'extern "C" int clean_pure_val();\n'
                f'extern "C" int clean_ctor_runs();\n'
                f'extern "C" int dirty_ctor_tag();\n'
                f'extern "C" int clean_fn_caller();\n'
                f'extern "C" int clean_data_dep();\n'
                f'extern "C" int clean_outer_val();\n'
                f'extern "C" int clean_weak_odr_val();\n'
                f'extern "C" int* clean_odr_addr();\n'
                f'extern "C" int* dirty_odr_addr();\n'
                f'extern "C" int clean_weak_odr_outer_val();\n'
                f'extern "C" int clean_weak_nonodr_val();\n'
                f'extern "C" int dirty_compute(const Payload& p);\n'
                f'int main() {{\n'
                f'  {init_p}\n'
                f'  std::printf("ppid=%d pure=%d ctor=%d dctor=%d fn=%d data=%d outer=%d '
                f'wodr=%d odr_same=%d wodr_outer=%d wnonodr=%d dirty=%d bonus=%d\\n",\n'
                f'              static_cast<int>(getppid()), clean_pure_val(), clean_ctor_runs(),\n'
                f'              dirty_ctor_tag(), clean_fn_caller(), clean_data_dep(),\n'
                f'              clean_outer_val(), clean_weak_odr_val(),\n'
                f'              clean_odr_addr() == dirty_odr_addr() ? 1 : 0,\n'
                f'              clean_weak_odr_outer_val(), clean_weak_nonodr_val(),\n'
                f'              dirty_compute(p), {bonus_expr});\n'
                f'  return 0;\n'
                f'}}\n',
            )
            if prev_ns > 0:
                ensure_newer_present(p, prev_ns)

        # Unchanged header defining weak_odr/linkonce_odr COMDAT symbols. Because dirty_mod.o
        # precedes clean_weak_odr_dep.o in link order, the manifest elects dirty_mod.o as the
        # winner, so addPreparedLinkGraph turns clean_weak_odr_dep.o's weak defs into external
        # references via G->makeExternal().
        tc.write_text(
            src_dir / "odr_common.h",
            '#pragma once\n'
            'inline int g_shared_odr = 55;\n'
            'template <int N>\n'
            'struct OdrHolder {\n'
            '  static constexpr int kVal = N;\n'
            '};\n'
            'struct SharedOdrBox {\n'
            '  virtual int value() const { return 55; }\n'
            '};\n',
        )
        tc.write_text(
            src_dir / "dirty_mod.cc",
            '#include "shared.h"\n'
            '#include "odr_common.h"\n'
            'static int g_dirty_ctor_tag = 0;\n'
            '__attribute__((constructor)) static void dirty_ctor() { g_dirty_ctor_tag = TAG; }\n'
            'extern "C" int dirty_ctor_tag() { return g_dirty_ctor_tag; }\n'
            'extern "C" int g_dirty_global = TAG;\n'
            'extern "C" int g_weak_override = TAG;\n'
            'extern "C" int* dirty_odr_addr() { return &g_shared_odr; }\n'
            'extern "C" const int* dirty_holder_addr() { return &OdrHolder<55>::kVal; }\n'
            'static SharedOdrBox g_dirty_box;\n'
            'extern "C" __attribute__((noinline)) SharedOdrBox* get_dirty_box() {\n'
            '  return &g_dirty_box;\n'
            '}\n'
            'extern "C" int dirty_tag_fn() { return TAG + (get_dirty_box()->value() - 55); }\n'
            'extern "C" int dirty_compute(const Payload& p) {\n'
            '  return TAG + p.a * 20 + p.b;\n'
            '}\n'
            '#if ADD_BONUS\n'
            'extern "C" int dirty_bonus_v2(const Payload& p) {\n'
            '  return TAG + p.a * 40 + p.b;\n'
            '}\n'
            '#endif\n',
        )
        # Clean TU calling a function in dirty_mod.cc (lazy stub safe -> preloads eagerly!).
        tc.write_text(
            src_dir / "clean_fn_caller.cc",
            'extern "C" int dirty_tag_fn();\n'
            'extern "C" int clean_fn_caller() { return dirty_tag_fn(); }\n',
        )
        # Clean TU referencing a global variable in dirty_mod.cc (1-hop non-function dep).
        tc.write_text(
            src_dir / "clean_data_dep.cc",
            'extern "C" int g_dirty_global;\n'
            'extern "C" int clean_data_dep() { return g_dirty_global; }\n',
        )
        # 2-hop transitive non-function dep chain: clean_outer -> clean_mid -> dirty_mod.
        # clean_outer is ordered BEFORE clean_mid so BFS must discover clean_mid -> dirty_mod
        # before adding clean_outer to ORC (proving zero Failed symbol poisoning!).
        tc.write_text(
            src_dir / "clean_mid.cc",
            'extern "C" int g_dirty_global;\n'
            'extern "C" int* const g_mid_dirty_ptr = &g_dirty_global;\n',
        )
        tc.write_text(
            src_dir / "clean_outer.cc",
            'extern "C" int* const g_mid_dirty_ptr;\n'
            'extern "C" int clean_outer_val() { return *g_mid_dirty_ptr + 1; }\n',
        )
        # FR-024a: Clean TU defining weak_odr/linkonce_odr COMDAT global + vtable whose
        # manifest winner is dirty_mod.o (loses_to_manifest -> G->makeExternal). Must be
        # deferred BEFORE entering ORC so zero symbols are poisoned in its batch!
        tc.write_text(
            src_dir / "clean_weak_odr_dep.cc",
            '#include "odr_common.h"\n'
            'extern "C" int g_weak_dep_anchor = 88;\n'
            'extern "C" int* clean_odr_addr() { return &g_shared_odr; }\n'
            'extern "C" const int* clean_holder_addr() { return &OdrHolder<55>::kVal; }\n'
            'static SharedOdrBox g_clean_box;\n'
            'extern "C" __attribute__((noinline)) SharedOdrBox* get_clean_box() {\n'
            '  return &g_clean_box;\n'
            '}\n'
            'extern "C" int clean_weak_odr_val() {\n'
            '  return g_shared_odr + get_clean_box()->value() + (*clean_holder_addr() - 55);\n'
            '}\n',
        )
        # FR-024a 2-hop: clean_weak_odr_outer -> clean_weak_odr_dep (strong global) ->
        # dirty_mod (losing weak_odr/linkonce_odr COMDAT). Ordered BEFORE clean_weak_odr_dep
        # in the warmset so BFS must inspect SF_Weak defined symbols on hop 2.
        tc.write_text(
            src_dir / "clean_weak_odr_outer.cc",
            'extern "C" int g_weak_dep_anchor;\n'
            'extern "C" int clean_weak_odr_outer_val() { return g_weak_dep_anchor + 1; }\n',
        )
        # FR-024a: Clean TU defining a non-ODR __attribute__((weak)) global overridden by a
        # strong definition in dirty_mod.o (strict ODR deferral -> must observe TAG=200).
        tc.write_text(
            src_dir / "clean_weak_nonodr.cc",
            'extern "C" __attribute__((weak)) int g_weak_override = 1;\n'
            'extern "C" int clean_weak_nonodr_val() { return g_weak_override; }\n',
        )
        # Completely clean TU with a runtime constructor for deferred --checkpoint-after-ctors
        # (also acts as a clean sibling sharing the preload batch with the deferred TUs).
        tc.write_text(
            src_dir / "clean_pure.cc",
            'static int g_ctor_count = 0;\n'
            '__attribute__((constructor)) static void pure_ctor() { ++g_ctor_count; }\n'
            'extern "C" int clean_pure_val() { return 77; }\n'
            'extern "C" int clean_ctor_runs() { return g_ctor_count; }\n',
        )
        tc.write_text(
            src_dir / "extra_mod.cc",
            'extern "C" int extra_mod_val() { return 42; }\n',
        )

        write_shared_h(tag=100, add_pad=False, add_bonus=False)
        write_main_cc(add_bonus=False)

        cxx_flags = " ".join(
            shlex.quote(f)
            for f in (
                *tc._GCC_FLAGS,
                "-std=c++20",
                "-fPIC",
                "-O1",
                "-flto=thin",
                "-fno-rtti",
                "-fno-exceptions",
                "-I../src",
            )
        )

        def write_build_ninja(include_extra_first: bool = False) -> None:
            extra_rule = "build obj/extra_mod.o: cxx ../src/extra_mod.cc\n" if include_extra_first else ""
            extra_dep = "obj/extra_mod.o " if include_extra_first else ""
            tc.write_text(
                out_dir / "build.ninja",
                f"rule cxx\n"
                f"  command = {shlex.quote(tc.CLANGXX)} {cxx_flags} -MMD -MF $out.d -c $in -o $out\n"
                f"  depfile = $out.d\n"
                f"  deps = gcc\n"
                f"\n"
                f"rule link\n"
                f"  command = touch LINK_WAS_RUN && touch $out\n"
                f"\n"
                f"{extra_rule}"
                f"build obj/main.o: cxx ../src/main.cc\n"
                f"build obj/dirty_mod.o: cxx ../src/dirty_mod.cc\n"
                f"build obj/clean_fn_caller.o: cxx ../src/clean_fn_caller.cc\n"
                f"build obj/clean_outer.o: cxx ../src/clean_outer.cc\n"
                f"build obj/clean_mid.o: cxx ../src/clean_mid.cc\n"
                f"build obj/clean_data_dep.o: cxx ../src/clean_data_dep.cc\n"
                f"build obj/clean_weak_odr_dep.o: cxx ../src/clean_weak_odr_dep.cc\n"
                f"build obj/clean_weak_odr_outer.o: cxx ../src/clean_weak_odr_outer.cc\n"
                f"build obj/clean_weak_nonodr.o: cxx ../src/clean_weak_nonodr.cc\n"
                f"build obj/clean_pure.o: cxx ../src/clean_pure.cc\n"
                f"build app: link {extra_dep}obj/main.o obj/dirty_mod.o "
                f"obj/clean_fn_caller.o obj/clean_outer.o obj/clean_mid.o "
                f"obj/clean_data_dep.o obj/clean_weak_odr_dep.o "
                f"obj/clean_weak_odr_outer.o obj/clean_weak_nonodr.o obj/clean_pure.o\n",
            )

        write_build_ninja(include_extra_first=False)

        base_env = os.environ.copy()
        base_env["LLVMVM_NINJA"] = ninja
        base_env["NINJA"] = ninja

        launcher = out_dir / "app-vm"
        shutil.copy2(bins.llvmvm, launcher)
        manifest = out_dir / "app-vm.llvmvm.manifest"

        # Initial build + full manifest.
        tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--reindex",
                "--full-reindex",
                "--manifest",
                str(manifest),
            ],
            env=base_env,
        )

        # Record full warmset covering all 5 modules.
        warmset = out_dir / "app.warmset"
        _, _, sess_ws = tc.make_session_env(tmp, session_id="ovp-rec")
        ws_env = dict(base_env)
        ws_env.update(sess_ws)
        ws_env["LLVMVM_RECORD_WARMSET"] = str(warmset)
        ws_env["LLVMVM_RECORD_WARMSET_MIN_MODULES"] = "1"
        r0 = tc.run_cmd(
            [
                str(bins.llvmvm),
                "run",
                "--no-control",
                "--cache-dir",
                str(cache_dir),
                str(manifest),
            ],
            env=ws_env,
        )
        kv0 = parse_kv(r0.stdout)
        assert (
            kv0["dirty"] == "325"
            and kv0["data"] == "100"
            and kv0["outer"] == "101"
            and kv0["fn"] == "100"
            and kv0["wodr"] == "110"
            and kv0["odr_same"] == "1"
            and kv0["wodr_outer"] == "89"
            and kv0["wnonodr"] == "100"
        ), kv0
        assert warmset.exists()

        # Reorder warmset so 2-hop outer modules explicitly precede their mid modules!
        ws_lines = warmset.read_text(encoding="utf-8").splitlines()
        ws_header = [l for l in ws_lines if not l.startswith("M ")]
        ws_mods = [l for l in ws_lines if l.startswith("M ")]
        ws_mods.sort(
            key=lambda l: (
                0
                if ("clean_outer" in l or "clean_weak_odr_outer" in l)
                else (2 if ("clean_mid" in l or "clean_weak_odr_dep" in l) else 1),
                l,
            )
        )
        tc.write_text(warmset, "\n".join(ws_header[:1] + ws_mods + ws_header[1:]) + "\n")

        # ------------------------------------------------------------------
        # Test 1: Overlapped boot with --exclude-dirty while dirty_mod.o is
        #         unreadable (chmod 000) -> fail-closed while fenced ->
        #         rebuild w/ ABI layout change + new symbol + --reindex ->
        #         warmset-preload --reload-manifest -> serve on same PID!
        # ------------------------------------------------------------------
        write_shared_h(tag=200, add_pad=True, add_bonus=True)
        write_main_cc(add_bonus=True)

        dirty_list = tmp / "dirty.list"
        dl_res = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--dry-run",
                "--write-dirty-list",
                str(dirty_list),
                "--json",
            ],
            env=base_env,
        )
        dl_json = json.loads(dl_res.stdout)
        assert dl_json["ok"] and dl_json["dirty_list_count"] == 2, dl_json
        dirty_lines = set(dirty_list.read_text(encoding="utf-8").splitlines())
        assert dirty_lines == {"obj/main.o", "obj/dirty_mod.o"}, dirty_lines

        # Make dirty_mod.o unreadable to prove overlapped preload reads ZERO dirty bytes!
        dirty_obj_path = out_dir / "obj/dirty_mod.o"
        os.chmod(dirty_obj_path, 0o000)

        zsock = tmp / "zygote.sock"
        zsid, ctrl_dir, sess_z = tc.make_session_env(tmp, session_id="ovp-zygote")
        z_env = dict(base_env)
        z_env.update(sess_z)
        z_env.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
        zproc = subprocess.Popen(
            [
                str(bins.llvmvm),
                "zygote",
                "--socket",
                str(zsock),
                "--control",
                "--hotswap-on-stale",
                "--checkpoint-after-ctors",
                "--warmset",
                str(warmset),
                "--exclude-dirty",
                str(dirty_list),
                "--preload-threads",
                "2",
                "--cache-dir",
                str(cache_dir),
                "--manifest",
                str(manifest),
                "--verbose",
            ],
            env=z_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_for_socket(zsock, zproc)
        ctrl_sock = ctrl_dir / "llvmvm" / zsid / f"proc-{zproc.pid}.sock"
        wait_for_socket(ctrl_sock, zproc)

        # Restore permissions now that overlapped preload has finished without touching dirty_mod.o.
        os.chmod(dirty_obj_path, 0o644)

        # Fail-closed check: client request while fence is armed MUST NOT run on the zygote!
        _, _, sess_c = tc.make_session_env(tmp, session_id="ovp-client")
        c_env = dict(base_env)
        c_env.update(sess_c)
        c_env["LLVMVM_TEST_ZYGOTE_SOCK"] = str(zsock)
        c_env["LLVMVM_CACHE_DIR"] = str(cache_dir)
        r_fenced = tc.run_cmd([str(launcher), "--single-process-tests"], env=c_env)
        kv_fenced = parse_kv(r_fenced.stdout)
        assert int(kv_fenced["ppid"]) != zproc.pid, (
            f"zygote served request while --exclude-dirty fence was active! kv={kv_fenced}"
        )

        # Finish the build + incremental reindex (new struct offset, TAG=200, new dirty_bonus_v2!).
        tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--reindex",
                "--manifest",
                str(manifest),
            ],
            env=base_env,
        )

        # Top-up via `warmset-preload <pid> --reload-manifest` WITHOUT repeating --warmset!
        wp_env = dict(base_env)
        wp_env.update(sess_z)
        wp_res = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "warmset-preload",
                str(zproc.pid),
                "--reload-manifest",
                "--json",
            ],
            env=wp_env,
        )
        wp_json = json.loads(wp_res.stdout)
        assert wp_json["ok"], wp_json
        assert wp_json["manifest_reloaded"] is True, wp_json
        assert wp_json["materialized_modules"] >= 8, (
            f"expected >=8 deferred modules (main, dirty_mod, clean_data_dep, clean_mid, "
            f"clean_outer, clean_weak_odr_dep, clean_weak_odr_outer, clean_weak_nonodr) "
            f"to top up: {wp_json}"
        )
        assert wp_json["skipped_errors"] == 0, wp_json

        # Run twice through the SAME persistent zygote — verify new ABI, new symbol, zero ORC
        # Failed symbols in 1-hop clean_data_dep & 2-hop clean_outer->clean_mid, and deferred ctor!
        for run_idx in range(2):
            r_post = tc.run_cmd([str(launcher), "--single-process-tests"], env=c_env)
            kv = parse_kv(r_post.stdout)
            assert int(kv["ppid"]) == zproc.pid, f"run {run_idx} fell back off zygote: {kv}"
            assert kv["pure"] == "77", kv
            assert kv["ctor"] == "1", f"expected checkpointed ctor=1, got {kv}"
            assert kv["dctor"] == "200", f"expected deferred dirty_ctor tag=200, got {kv}"
            assert kv["fn"] == "200", f"lazy fn stub did not bind to new dirty_mod: {kv}"
            assert kv["data"] == "200", f"clean_data_dep did not load cleanly post-fence: {kv}"
            assert kv["outer"] == "201", f"2-hop clean_outer->clean_mid failed post-fence: {kv}"
            assert kv["wodr"] == "110", f"weak_odr COMDAT dep failed post-fence: {kv}"
            assert kv["odr_same"] == "1", f"weak_odr ODR address identity broken: {kv}"
            assert kv["wodr_outer"] == "89", f"2-hop weak_odr outer dep failed post-fence: {kv}"
            assert kv["wnonodr"] == "200", f"weak non-ODR global did not resolve to TAG=200: {kv}"
            assert kv["dirty"] == "425", f"ABI layout mismatch (expected 425): {kv}"
            assert kv["bonus"] == "625", f"new symbol dirty_bonus_v2 failed: {kv}"
        print("  [1/3] Overlapped preload + unreadable dirty_mod + 2-hop BFS fence + manifest reload + deferred checkpoint: PASS")

        # ------------------------------------------------------------------
        # Test 2: manifest_layout_changed fails closed when ModuleIds shift
        # ------------------------------------------------------------------
        write_build_ninja(include_extra_first=True)
        tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--reindex",
                "--full-reindex",
                "--manifest",
                str(manifest),
            ],
            env=base_env,
        )
        wp_fail = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "warmset-preload",
                str(zproc.pid),
                "--reload-manifest",
            ],
            env=wp_env,
            check=False,
        )
        assert wp_fail.returncode != 0, f"expected manifest_layout_changed failure, got rc=0"
        combined_err = wp_fail.stdout + wp_fail.stderr
        assert "manifest_layout_changed" in combined_err, (
            f"expected manifest_layout_changed diagnostic, got: {combined_err}"
        )

        zproc.terminate()
        _, zerr = zproc.communicate(timeout=10)
        zproc = None
        assert "Failed to materialize symbols" not in zerr, (
            f"ORC poisoned symbols during fenced preload!\n{zerr}"
        )
        assert "excluded by dirty fence" not in zerr, (
            f"ManifestDefGenerator hit dirty fence instead of pre-add deferral!\n{zerr}"
        )
        assert "ORC error:" not in zerr, f"unexpected ORC error during fenced preload!\n{zerr}"
        assert "skipping '" not in zerr, f"unexpected skipped symbol during preload!\n{zerr}"
        assert "skipped_errors=0" in zerr, f"expected skipped_errors=0 in zygote log!\n{zerr}"
        print("  [2/3] manifest_layout_changed safety rejection + zero ORC poisoning verified: PASS")

        # ------------------------------------------------------------------
        # Test 3: --exclude-dirty also parses 4-column .llvmvm_dirty_objs.tsv
        # ------------------------------------------------------------------
        dirty_tsv = tmp / "dirty.tsv"
        tc.write_text(
            dirty_tsv,
            f"# comment line\n"
            f"obj/dirty_mod.o\t../src/dirty_mod.cc\t{out_dir}\t123456789\n",
        )
        zsock2 = tmp / "zygote2.sock"
        zsid2, ctrl_dir2, sess_z2 = tc.make_session_env(tmp, session_id="ovp-tsv")
        z_env2 = dict(base_env)
        z_env2.update(sess_z2)
        z_env2.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
        zproc2 = subprocess.Popen(
            [
                str(bins.llvmvm),
                "zygote",
                "--socket",
                str(zsock2),
                "--control",
                "--warmset",
                str(warmset),
                "--exclude-dirty",
                str(dirty_tsv),
                "--cache-dir",
                str(cache_dir),
                "--manifest",
                str(manifest),
            ],
            env=z_env2,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_for_socket(zsock2, zproc2)
        ctrl_sock2 = ctrl_dir2 / "llvmvm" / zsid2 / f"proc-{zproc2.pid}.sock"
        wait_for_socket(ctrl_sock2, zproc2)

        wp_env2 = dict(base_env)
        wp_env2.update(sess_z2)
        wp2 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "warmset-preload",
                str(zproc2.pid),
                "--warmset",
                str(warmset),
                "--reload-manifest",
                "--json",
            ],
            env=wp_env2,
        )
        wp2_json = json.loads(wp2.stdout)
        assert wp2_json["ok"] and wp2_json["manifest_reloaded"] is True, wp2_json
        assert wp2_json["materialized_modules"] >= 2, wp2_json

        zproc2.terminate()
        zproc2.wait(timeout=10)
        zproc2 = None
        print("  [3/3] 4-column TSV parsing in --exclude-dirty: PASS")

        print("m3_overlapped_preload: ALL 3 SUITES PASSED")
        return 0
    finally:
        if dirty_obj_path is not None and dirty_obj_path.exists():
            try:
                os.chmod(dirty_obj_path, 0o644)
            except OSError:
                pass
        for proc in (zproc, zproc2):
            if proc is not None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
