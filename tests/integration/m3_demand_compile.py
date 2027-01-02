#!/usr/bin/env python3
"""M3 Regression: FR-017b DemandCompiler & demand_compile RPC end-to-end verification."""

from __future__ import annotations

import concurrent.futures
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


def send_json_rpc(sock_path: Path, method: str, params: dict) -> dict:
    payload = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}) + "\n"
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(30.0)
    try:
        s.connect(str(sock_path))
        s.sendall(payload.encode("utf-8"))
        chunks: list[bytes] = []
        while True:
            data = s.recv(65536)
            if not data:
                break
            chunks.append(data)
            if b"\n" in data:
                break
        return json.loads(b"".join(chunks).decode("utf-8").strip())
    finally:
        s.close()


def main() -> int:
    ninja = find_ninja()
    if not ninja:
        print("SKIP: ninja not found on PATH or LLVMVM_NINJA")
        return 0

    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_demand_compile_"))
    zproc: subprocess.Popen | None = None
    try:
        src_dir = tmp / "src"
        out_dir = tmp / "out"
        ov_dir = tmp / "overlay"
        cache_dir = tmp / "objcache"
        src_dir.mkdir(parents=True)
        (out_dir / "obj").mkdir(parents=True)
        ov_dir.mkdir(parents=True)

        def write_shared_header(tag: int, add_pad: bool, enable_bonus_v2: bool) -> int:
            prev_ns = (src_dir / "shared.h").stat().st_mtime_ns if (src_dir / "shared.h").exists() else 0
            pad_field = "  int pad;\n" if add_pad else ""
            bonus_decl = (
                "namespace ColdNewHelper {\n"
                "int BonusV2(const Payload& p);\n"
                "}\n"
                if enable_bonus_v2
                else ""
            )
            tc.write_text(
                src_dir / "shared.h",
                f"#pragma once\n"
                f"#define SHARED_TAG {tag}\n"
                f"#define ENABLE_BONUS_V2 {1 if enable_bonus_v2 else 0}\n"
                f"struct Payload {{\n"
                f"  int a;\n"
                f"{pad_field}"
                f"  int b;\n"
                f"}};\n"
                f"{bonus_decl}",
            )
            if prev_ns > 0:
                ensure_newer_present(src_dir / "shared.h", prev_ns)
            return (src_dir / "shared.h").stat().st_mtime_ns

        def write_main_cc(enable_bonus_v2: bool) -> None:
            prev_ns = (src_dir / "main.cc").stat().st_mtime_ns if (src_dir / "main.cc").exists() else 0
            if enable_bonus_v2:
                init_payload = "Payload p{10, 999, 25};"
                bonus_branch = (
                    '  if (mode == "cold_new") {\n'
                    '    std::printf("cold_new=%d\\n", ColdNewHelper::BonusV2(p));\n'
                    '    return 0;\n'
                    '  }\n'
                )
            else:
                init_payload = (
                    "#if SHARED_TAG >= 200\n"
                    "  Payload p{10, 999, 25};\n"
                    "#else\n"
                    "  Payload p{10, 25};\n"
                    "#endif"
                )
                bonus_branch = ""
            tc.write_text(
                src_dir / "main.cc",
                f'#include <cstdio>\n'
                f'#include <string>\n'
                f'#include "shared.h"\n'
                f'extern "C" int hot_compute(const Payload& p);\n'
                f'extern "C" int cold_compute(const Payload& p);\n'
                f'extern "C" int thin_cold_compute(const Payload& p);\n'
                f'extern "C" int cold_rpc_compute(const Payload& p);\n'
                f'extern "C" int cold_new_v1(const Payload& p);\n'
                f'extern "C" int untouched_compute(const Payload& p);\n'
                f'int main(int argc, char** argv) {{\n'
                f'  std::string mode = "hot";\n'
                f'  for (int i = 1; i < argc; ++i) {{\n'
                f'    std::string arg = argv[i];\n'
                f'    if (!arg.empty() && arg[0] != \'-\') mode = arg;\n'
                f'  }}\n'
                f'  {init_payload}\n'
                f'  if (mode == "hot") {{\n'
                f'    std::printf("hot=%d\\n", hot_compute(p));\n'
                f'    return 0;\n'
                f'  }}\n'
                f'  if (mode == "cold") {{\n'
                f'    std::printf("cold=%d\\n", cold_compute(p));\n'
                f'    return 0;\n'
                f'  }}\n'
                f'  if (mode == "thin") {{\n'
                f'    std::printf("thin=%d\\n", thin_cold_compute(p));\n'
                f'    return 0;\n'
                f'  }}\n'
                f'  if (mode == "cold_rpc") {{\n'
                f'    std::printf("cold_rpc=%d\\n", cold_rpc_compute(p));\n'
                f'    return 0;\n'
                f'  }}\n'
                f'{bonus_branch}'
                f'  if (mode == "never_unused") {{\n'
                f'    std::printf("%d %d\\n", cold_new_v1(p), untouched_compute(p));\n'
                f'  }}\n'
                f'  return 1;\n'
                f'}}\n',
            )
            if prev_ns > 0:
                ensure_newer_present(src_dir / "main.cc", prev_ns)

        tc.write_text(
            src_dir / "hot_mod.cc",
            '#include "shared.h"\n'
            'extern "C" int hot_compute(const Payload& p) {\n'
            '  return SHARED_TAG + p.a + p.b;\n'
            '}\n',
        )
        tc.write_text(
            src_dir / "cold_mod.cc",
            '#include "shared.h"\n'
            'extern "C" int cold_compute(const Payload& p) {\n'
            '  return SHARED_TAG + p.a * 10 + p.b;\n'
            '}\n',
        )
        tc.write_text(
            src_dir / "thin_cold.cc",
            '#include "shared.h"\n'
            'extern "C" int thin_cold_compute(const Payload& p) {\n'
            '  return SHARED_TAG + p.a * 20 + p.b;\n'
            '}\n',
        )
        tc.write_text(
            src_dir / "cold_rpc_mod.cc",
            '#include "shared.h"\n'
            'extern "C" int cold_rpc_compute(const Payload& p) {\n'
            '  return SHARED_TAG + p.a * 30 + p.b;\n'
            '}\n',
        )
        tc.write_text(
            src_dir / "cold_new_mod.cc",
            '#include "shared.h"\n'
            'extern "C" int cold_new_v1(const Payload& p) { return SHARED_TAG + p.b; }\n'
            '#if ENABLE_BONUS_V2\n'
            'namespace ColdNewHelper {\n'
            'int BonusV2(const Payload& p) {\n'
            '  return SHARED_TAG + p.a * 40 + p.b;\n'
            '}\n'
            '}\n'
            '#endif\n',
        )
        tc.write_text(
            src_dir / "untouched_cold.cc",
            '#include "shared.h"\n'
            'extern "C" int untouched_compute(const Payload& p) {\n'
            '  return SHARED_TAG + p.a * 50 + p.b;\n'
            '}\n',
        )

        write_shared_header(tag=100, add_pad=False, enable_bonus_v2=False)
        write_main_cc(enable_bonus_v2=False)

        cxx_flags = " ".join(
            shlex.quote(f)
            for f in (
                *tc._GCC_FLAGS,
                "-std=c++20",
                "-fPIC",
                "-O1",
                "-flto=thin",
                "-I../src",
            )
        )
        tc.write_text(
            out_dir / "build.ninja",
            f"rule cxx\n"
            f"  command = {shlex.quote(tc.CLANGXX)} {cxx_flags} -MMD -MF $out.d -c $in -o $out\n"
            f"  depfile = $out.d\n"
            f"  deps = gcc\n"
            f"\n"
            f"rule alink_thin\n"
            f"  command = rm -f $out && {shlex.quote(tc.LLVM_AR)} rcsT $out $in\n"
            f"\n"
            f"rule link\n"
            f"  command = touch LINK_WAS_RUN && touch $out\n"
            f"\n"
            f"build obj/main.o: cxx ../src/main.cc\n"
            f"build obj/hot_mod.o: cxx ../src/hot_mod.cc\n"
            f"build obj/cold_mod.o: cxx ../src/cold_mod.cc\n"
            f"build obj/thin_cold.o: cxx ../src/thin_cold.cc\n"
            f"build obj/cold_rpc_mod.o: cxx ../src/cold_rpc_mod.cc\n"
            f"build obj/cold_new_mod.o: cxx ../src/cold_new_mod.cc\n"
            f"build obj/untouched_cold.o: cxx ../src/untouched_cold.cc\n"
            f"build obj/libthin.a: alink_thin obj/thin_cold.o\n"
            f"build app: link obj/main.o obj/hot_mod.o obj/cold_mod.o obj/libthin.a "
            f"obj/cold_rpc_mod.o obj/cold_new_mod.o obj/untouched_cold.o\n",
        )

        base_env = os.environ.copy()
        base_env["LLVMVM_NINJA"] = ninja
        base_env["NINJA"] = ninja
        base_env["LLVMVM_CTL_BIN"] = str(bins.llvmvm_ctl)

        # Initial full build of all objects + manifest (no native link).
        launcher = out_dir / "app-vm"
        shutil.copy2(bins.llvmvm, launcher)
        manifest = out_dir / "app-vm.llvmvm.manifest"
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
        assert not (out_dir / "LINK_WAS_RUN").exists()

        # Record warmset from hot-only execution so only main.o + hot_mod.o are hot.
        warmset = out_dir / "app.warmset"
        _, _, sess_ws = tc.make_session_env(tmp, session_id="dc-warmset")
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
                "--",
                "hot",
            ],
            env=ws_env,
        )
        assert r0.stdout.strip() == "hot=135", f"unexpected baseline hot output: {r0.stdout!r}"
        assert warmset.exists()

        # ------------------------------------------------------------------
        # Test 1: ABI-breaking struct layout change + --lazy-dirty + overlay demand-compile
        # ------------------------------------------------------------------
        cold_base_mtime = (out_dir / "obj/cold_mod.o").stat().st_mtime_ns
        thin_base_mtime = (out_dir / "obj/thin_cold.o").stat().st_mtime_ns
        rpc_base_mtime = (out_dir / "obj/cold_rpc_mod.o").stat().st_mtime_ns
        untouched_base_mtime = (out_dir / "obj/untouched_cold.o").stat().st_mtime_ns

        write_shared_header(tag=200, add_pad=True, enable_bonus_v2=False)

        lazy_res = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--lazy-dirty",
                "--warmset",
                str(warmset),
                "--overlay-dir",
                str(ov_dir),
                "--reindex",
                "--manifest",
                str(manifest),
                "--json",
            ],
            env=base_env,
        )
        lazy_json = json.loads(lazy_res.stdout)
        assert lazy_json["ok"], f"lazy-dirty failed: {lazy_json}"
        assert lazy_json["lazy_objs"] >= 4, f"expected >=4 deferred cold objs: {lazy_json}"
        assert (ov_dir / ".llvmvm_dirty_objs.tsv").exists()
        assert (out_dir / "obj/cold_mod.o").stat().st_mtime_ns == cold_base_mtime
        assert (out_dir / "obj/thin_cold.o").stat().st_mtime_ns == thin_base_mtime
        assert (out_dir / "obj/cold_rpc_mod.o").stat().st_mtime_ns == rpc_base_mtime
        assert (out_dir / "obj/untouched_cold.o").stat().st_mtime_ns == untouched_base_mtime

        def run_vm(
            mode: str,
            tag: str,
            use_overlay: bool = True,
            extra_env: dict[str, str] | None = None,
            check: bool = True,
        ) -> subprocess.CompletedProcess[str]:
            _, _, sess_env = tc.make_session_env(tmp, session_id=f"dc-{tag}")
            env = dict(base_env)
            env.update(sess_env)
            env.pop("LLVMVM_CONTROL_SOCK", None)
            env.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
            env.pop("LLVMVM_DEMAND_COMPILE_VIA_RPC", None)
            if extra_env:
                env.update(extra_env)
            cmd = [
                str(bins.llvmvm),
                "run",
                "--no-control",
                "--cache-dir",
                str(cache_dir),
            ]
            if use_overlay:
                cmd += ["--overlay-dir", str(ov_dir)]
            cmd += [str(manifest), "--", mode]
            return tc.run_cmd(cmd, env=env, check=check)

        # Hot path executes with zero demand-compiles and sees new ABI + SHARED_TAG=200.
        r_hot = run_vm("hot", "t1-hot")
        assert r_hot.stdout.strip() == "hot=235", f"expected hot=235, got {r_hot.stdout!r}"
        assert "[llvmvm:demand-compile]" not in r_hot.stderr, r_hot.stderr

        # Cold path triggers demand-compile into overlay; proves new struct offset (b=25, not pad=999)!
        r_cold = run_vm("cold", "t1-cold-1")
        assert r_cold.stdout.strip() == "cold=325", (
            f"ABI mismatch or stale code! expected cold=325, got {r_cold.stdout!r}\n"
            f"stderr={r_cold.stderr}"
        )
        assert "[llvmvm:demand-compile] obj/cold_mod.o" in r_cold.stderr, r_cold.stderr
        assert "local)" in r_cold.stderr, r_cold.stderr
        assert (ov_dir / "obj/cold_mod.o").exists()
        assert (out_dir / "obj/cold_mod.o").stat().st_mtime_ns == cold_base_mtime
        assert not (ov_dir / "obj/untouched_cold.o").exists()

        # Second cold run hits fresh overlay + ObjectCache with zero recompile!
        r_cold_2 = run_vm("cold", "t1-cold-2")
        assert r_cold_2.stdout.strip() == "cold=325", r_cold_2.stdout
        assert "[llvmvm:demand-compile]" not in r_cold_2.stderr, r_cold_2.stderr
        print("  [1/6] ABI-sound local demand-compile into overlay + repeat cache hit: PASS")

        # ------------------------------------------------------------------
        # Test 2: Thin-archive member demand-compile (`obj/libthin.a(thin_cold.o)`)
        # ------------------------------------------------------------------
        r_thin = run_vm("thin", "t2-thin")
        assert r_thin.stdout.strip() == "thin=425", (
            f"thin-archive demand compile failed: expected thin=425, got {r_thin.stdout!r}\n"
            f"stderr={r_thin.stderr}"
        )
        assert "[llvmvm:demand-compile] obj/thin_cold.o" in r_thin.stderr, r_thin.stderr
        assert (ov_dir / "obj/thin_cold.o").exists()
        assert (out_dir / "obj/thin_cold.o").stat().st_mtime_ns == thin_base_mtime
        print("  [2/6] Thin-archive member demand-compile: PASS")

        # ------------------------------------------------------------------
        # Test 3: Unresolved new symbol fallback (`tryResolveUnresolved` + deferred canon stub)
        # ------------------------------------------------------------------
        write_shared_header(tag=200, add_pad=True, enable_bonus_v2=True)
        write_main_cc(enable_bonus_v2=True)
        lazy_res2 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--lazy-dirty",
                "--warmset",
                str(warmset),
                "--overlay-dir",
                str(ov_dir),
                "--reindex",
                "--manifest",
                str(manifest),
                "--json",
            ],
            env=base_env,
        )
        lazy_json2 = json.loads(lazy_res2.stdout)
        assert lazy_json2["ok"], lazy_json2
        assert "obj/cold_new_mod.o" in (ov_dir / ".llvmvm_dirty_objs.tsv").read_text()

        # app.manifest has never indexed ColdNewHelper::BonusV2 — ORC must recover via D_lazy!
        r_new = run_vm("cold_new", "t3-unresolved")
        assert r_new.stdout.strip() == "cold_new=625", (
            f"unresolved symbol demand-compile failed: expected cold_new=625, got {r_new.stdout!r}\n"
            f"stderr={r_new.stderr}"
        )
        assert "[llvmvm:demand-compile] obj/cold_new_mod.o" in r_new.stderr, r_new.stderr
        assert (ov_dir / "obj/cold_new_mod.o").exists()
        assert not (ov_dir / "obj/untouched_cold.o").exists()
        print("  [3/6] Unresolved new-symbol D_lazy fallback + deferred canon stub: PASS")

        # ------------------------------------------------------------------
        # Test 4: `demand_compile` RPC via persistent `--control` zygote + allowlist security
        # ------------------------------------------------------------------
        # 4a. Fail closed if LLVMVM_DEMAND_COMPILE_VIA_RPC=1 is set without LLVMVM_CONTROL_SOCK.
        r_fail_closed = run_vm(
            "cold_rpc",
            "t4-no-sock",
            extra_env={"LLVMVM_DEMAND_COMPILE_VIA_RPC": "1"},
            check=False,
        )
        assert r_fail_closed.returncode != 0, (
            "LLVMVM_DEMAND_COMPILE_VIA_RPC=1 without LLVMVM_CONTROL_SOCK must fail closed"
        )
        assert not (ov_dir / "obj/cold_rpc_mod.o").exists()

        zsock = tmp / "zygote.sock"
        zsid, ctrl_dir, sess_z = tc.make_session_env(tmp, session_id="dc-zygote")
        z_env = dict(base_env)
        z_env.update(sess_z)
        z_env.pop("LLVMVM_CONTROL_SOCK", None)
        z_env.pop("LLVMVM_TEST_ZYGOTE_SOCK", None)
        zproc = subprocess.Popen(
            [
                str(bins.llvmvm),
                "zygote",
                "--socket",
                str(zsock),
                "--control",
                "--warmset",
                str(warmset),
                "--overlay-dir",
                str(ov_dir),
                "--cache-dir",
                str(cache_dir),
                "--manifest",
                str(manifest),
            ],
            env=z_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_for_socket(zsock, zproc)

        # Find the zygote's control socket under ctrl_dir/llvmvm/<zsid>/proc-<pid>.sock.
        ctrl_sock = ctrl_dir / "llvmvm" / zsid / f"proc-{zproc.pid}.sock"
        wait_for_socket(ctrl_sock, zproc)

        # 4b. Verify strict allowlist rejections on `demand_compile` RPC.
        resp_trav = send_json_rpc(ctrl_sock, "demand_compile", {"rel_obj_path": "../evil.o"})
        assert "error" in resp_trav, f"expected traversal rejection, got {resp_trav}"

        resp_override = send_json_rpc(
            ctrl_sock,
            "demand_compile",
            {"rel_obj_path": "obj/cold_rpc_mod.o", "source_file": "/etc/passwd"},
        )
        assert "error" in resp_override, f"expected override rejection, got {resp_override}"

        resp_not_dirty = send_json_rpc(
            ctrl_sock, "demand_compile", {"rel_obj_path": "obj/hot_mod.o"}
        )
        assert "error" in resp_not_dirty, f"expected non-TSV rejection, got {resp_not_dirty}"

        # 4c. Delegate `cold_rpc` via launcher -> persistent zygote with explicit RPC opt-in.
        assert not (ov_dir / "obj/cold_rpc_mod.o").exists()
        _, _, sess_c = tc.make_session_env(tmp, session_id="dc-zygote-client")
        c_env = dict(base_env)
        c_env.update(sess_c)
        c_env["LLVMVM_TEST_ZYGOTE_SOCK"] = str(zsock)
        c_env["LLVMVM_OBJ_OVERLAY_DIR"] = str(ov_dir)
        c_env["LLVMVM_CACHE_DIR"] = str(cache_dir)
        c_env["LLVMVM_DEMAND_COMPILE_VIA_RPC"] = "1"
        c_env.pop("LLVMVM_CONTROL_SOCK", None)
        r_rpc = tc.run_cmd(
            [str(launcher), "--single-process-tests", "cold_rpc"],
            env=c_env,
        )
        assert r_rpc.stdout.strip() == "cold_rpc=525", (
            f"RPC demand compile failed: expected cold_rpc=525, got {r_rpc.stdout!r}\n"
            f"stderr={r_rpc.stderr}"
        )
        assert "[llvmvm:demand-compile] obj/cold_rpc_mod.o" in r_rpc.stderr, r_rpc.stderr
        assert "rpc)" in r_rpc.stderr, f"expected RPC compile path in stderr: {r_rpc.stderr}"
        assert (ov_dir / "obj/cold_rpc_mod.o").exists()
        assert (out_dir / "obj/cold_rpc_mod.o").stat().st_mtime_ns == rpc_base_mtime
        assert not (ov_dir / "obj/untouched_cold.o").exists()

        # Shut down zygote cleanly before Test 5.
        zproc.terminate()
        zproc.wait(timeout=10)
        zproc = None
        print("  [4/6] demand_compile RPC via passive zygote + allowlist rejection: PASS")

        # ------------------------------------------------------------------
        # Test 5: Multi-cycle dirty_since_ns advance + in-place fallback + full build clears TSV
        # ------------------------------------------------------------------
        write_shared_header(tag=300, add_pad=True, enable_bonus_v2=True)
        lazy_res3 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--lazy-dirty",
                "--warmset",
                str(warmset),
                "--overlay-dir",
                str(ov_dir),
                "--reindex",
                "--manifest",
                str(manifest),
                "--json",
            ],
            env=base_env,
        )
        assert json.loads(lazy_res3.stdout)["ok"]

        # Existing overlay/obj/cold_mod.o is now older than new dirty_since_ns -> must recompile!
        r_c3 = run_vm("cold", "t5-reedit")
        assert r_c3.stdout.strip() == "cold=425", f"expected cold=425, got {r_c3.stdout!r}"
        assert "[llvmvm:demand-compile] obj/cold_mod.o" in r_c3.stderr, r_c3.stderr

        # In-place mode (no --overlay-dir): updates out/obj/cold_rpc_mod.o directly.
        r_inplace = run_vm("cold_rpc", "t5-inplace", use_overlay=False)
        assert r_inplace.stdout.strip() == "cold_rpc=625", (
            f"in-place demand compile failed: expected cold_rpc=625, got {r_inplace.stdout!r}\n"
            f"stderr={r_inplace.stderr}"
        )
        assert "[llvmvm:demand-compile] obj/cold_rpc_mod.o" in r_inplace.stderr, r_inplace.stderr
        assert (out_dir / "obj/cold_rpc_mod.o").stat().st_mtime_ns != rpc_base_mtime

        # Full build-objs (without --lazy-dirty) clears .llvmvm_dirty_objs.tsv everywhere.
        tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--overlay-dir",
                str(ov_dir),
                "--reindex",
                "--manifest",
                str(manifest),
            ],
            env=base_env,
        )
        assert not (out_dir / ".llvmvm_dirty_objs.tsv").exists()
        assert not (ov_dir / ".llvmvm_dirty_objs.tsv").exists()
        print("  [5/6] Multi-cycle dirty_since_ns + in-place mode + full build cleanup: PASS")

        # ------------------------------------------------------------------
        # Test 6: Concurrent 4-worker flock coordination on the same deferred cold TU
        # ------------------------------------------------------------------
        write_shared_header(tag=400, add_pad=True, enable_bonus_v2=True)
        lazy_res4 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "build-objs",
                "--out-dir",
                str(out_dir),
                "--target",
                "app",
                "--lazy-dirty",
                "--warmset",
                str(warmset),
                "--overlay-dir",
                str(ov_dir),
                "--reindex",
                "--manifest",
                str(manifest),
                "--json",
            ],
            env=base_env,
        )
        assert json.loads(lazy_res4.stdout)["ok"]

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            futs = [pool.submit(run_vm, "cold", f"t6-par-{i}") for i in range(4)]
            results = [f.result() for f in futs]

        compile_hits = 0
        for idx, res in enumerate(results):
            assert res.stdout.strip() == "cold=525", f"worker {idx} got {res.stdout!r}"
            if "[llvmvm:demand-compile] obj/cold_mod.o" in res.stderr:
                compile_hits += 1
        assert compile_hits == 1, (
            f"expected exactly 1 demand compile across 4 concurrent workers (flock dedup), "
            f"got {compile_hits}"
        )
        print("  [6/6] Concurrent 4-worker flock dedup: PASS")

        print("m3_demand_compile: ALL 6 SUITES PASSED")
        return 0
    finally:
        if zproc is not None:
            zproc.terminate()
            try:
                zproc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                zproc.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
