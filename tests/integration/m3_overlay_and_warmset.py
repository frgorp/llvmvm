#!/usr/bin/env python3
"""M3 Regression: FR-005 multi-role warmset dir, FR-006b isolated object overlay, FR-007a incremental preload_warmset RPC."""

from __future__ import annotations

import hashlib
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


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
    raise TimeoutError(f"timed out waiting for zygote socket {sock_path}")


def file_sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def parse_kv(line: str) -> dict[str, str]:
    out: dict[str, str] = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_ov_ws_"))
    zproc: subprocess.Popen | None = None
    try:
        base_dir = tmp / "out"
        sub_dir = base_dir / "sub"
        ov_dir = tmp / "overlay"
        ws_dir = tmp / "warmsets"
        cache_dir = tmp / "objcache"
        sub_dir.mkdir(parents=True)
        ov_dir.mkdir(parents=True)

        def write_common(val: int) -> None:
            tc.write_text(
                tmp / "common.cc",
                f'extern "C" int common_val(int x) {{ return x + {val}; }}\n',
            )

        def write_thin_mod(val: int) -> None:
            tc.write_text(
                tmp / "thin_mod.cc",
                f'extern "C" int thin_val(int x) {{ return x + {val}; }}\n',
            )

        def write_cold_extra(val: int) -> None:
            tc.write_text(
                tmp / "cold_extra.cc",
                f'extern "C" int cold_extra_val(int x) {{ return x + {val}; }}\n',
            )

        def write_sample_unittest(val: int) -> None:
            tc.write_text(
                tmp / "sample_unittest.cc",
                f'extern "C" int sample_ut_val() {{ return {val}; }}\n',
            )

        tc.write_text(
            tmp / "utility_mod.cc",
            'extern "C" int utility_val() { return 77; }\n',
        )
        tc.write_text(
            tmp / "renderer_mod.cc",
            'extern "C" int renderer_val() { return 88; }\n',
        )
        write_common(100)
        write_thin_mod(300)
        write_cold_extra(500)
        write_sample_unittest(11)

        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

extern "C" int common_val(int x);
extern "C" int thin_val(int x);
extern "C" int utility_val();
extern "C" int renderer_val();
extern "C" int cold_extra_val(int x);
extern "C" int sample_ut_val();

int main(int argc, char** argv) {
  std::string type_val;
  bool use_cold = false;
  int x = 5;
  for (int i = 1; i < argc; ++i) {
    std::string a(argv[i]);
    if (a.rfind("--type=", 0) == 0) type_val = a.substr(7);
    else if (a == "--use-cold") use_cold = true;
    else if (a.rfind("--x=", 0) == 0) x = std::atoi(a.c_str() + 4);
  }
  int role_v = 0;
  if (type_val == "utility") role_v = utility_val();
  else if (type_val == "renderer") role_v = renderer_val();
  int cold_v = use_cold ? cold_extra_val(x) : -1;
  std::printf(
      "RES pid=%ld ppid=%ld common=%d thin=%d role=%d ut=%d cold=%d\n",
      static_cast<long>(getpid()), static_cast<long>(getppid()),
      common_val(x), thin_val(x), role_v, sample_ut_val(), cold_v);
  return 0;
}
""",
        )

        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", base_dir / "main.o")
        common_o = tc.compile_cxx_bitcode(tmp / "common.cc", base_dir / "common.o")
        util_o = tc.compile_cxx_bitcode(tmp / "utility_mod.cc", base_dir / "utility_mod.o")
        rend_o = tc.compile_cxx_bitcode(tmp / "renderer_mod.cc", base_dir / "renderer_mod.o")
        cold_o = tc.compile_cxx_bitcode(tmp / "cold_extra.cc", base_dir / "cold_extra.o")
        ut_o = tc.compile_cxx_bitcode(tmp / "sample_unittest.cc", base_dir / "sample_unittest.o")
        thin_o = tc.compile_cxx_bitcode(tmp / "thin_mod.cc", sub_dir / "thin_mod.o")
        thin_a = tc.make_thin_archive([thin_o], base_dir / "libthin.a")

        launcher = base_dir / "app-vm"
        shutil.copy2(bins.llvmvm, launcher)
        launcher.chmod(0o755)
        manifest = base_dir / "app-vm.llvmvm.manifest"

        tc.run_cmd(
            [
                str(bins.llvmvm_index),
                "-o",
                str(manifest),
                "--base-dir",
                str(base_dir),
                str(main_o),
                str(common_o),
                str(util_o),
                str(rend_o),
                str(cold_o),
                str(ut_o),
                str(thin_a),
                "-lstdc++",
            ]
        )

        sid, ctrl_dir, base_sess_env = tc.make_session_env(tmp, session_id="ov-ws")

        def make_env() -> dict[str, str]:
            env = dict(base_sess_env)
            env["LLVMVM_CACHE_DIR"] = str(cache_dir)
            for k in (
                "LLVMVM_TEST_ZYGOTE_SOCK",
                "LLVMVM_TEST_ZYGOTE",
                "LLVMVM_SUBPROC_ZYGOTE_SOCK",
                "LLVMVM_SUBPROC_ZYGOTE",
                "LLVMVM_RECORD_WARMSET",
                "LLVMVM_RECORD_WARMSET_DIR",
                "LLVMVM_WARMSET_PATH",
                "LLVMVM_WARMSET_DIR",
                "LLVMVM_OBJ_OVERLAY_DIR",
            ):
                env.pop(k, None)
            return env

        # ------------------------------------------------------------------
        # 1. FR-005: Multi-role warmset recording via LLVMVM_RECORD_WARMSET_DIR
        # ------------------------------------------------------------------
        env_rec = make_env()
        env_rec["LLVMVM_RECORD_WARMSET_DIR"] = str(ws_dir)
        tc.run_cmd([str(launcher), "--single-process-tests"], env=env_rec)
        tc.run_cmd([str(launcher), "--type=utility"], env=env_rec)
        tc.run_cmd([str(launcher), "--type=renderer"], env=env_rec)

        ws_files = sorted(p.name for p in ws_dir.glob("*.warmset"))
        assert not list(ws_dir.glob("*.tmp.*")), "stray temp file left in warmset dir"
        assert any(n.startswith("browser_") for n in ws_files), ws_files
        assert any(n.startswith("utility_") for n in ws_files), ws_files
        assert any(n.startswith("renderer_") for n in ws_files), ws_files

        util_ws_text = next(ws_dir.glob("utility_*.warmset")).read_text()
        rend_ws_text = next(ws_dir.glob("renderer_*.warmset")).read_text()
        assert "utility_mod.o" in util_ws_text, util_ws_text
        assert "renderer_mod.o" in rend_ws_text, rend_ws_text
        for p in ws_dir.glob("*.warmset"):
            txt = p.read_text()
            assert "sample_unittest.o" not in txt, f"unittest leaked into {p.name}"
            assert "cold_extra.o" not in txt, f"unused cold_extra.o in {p.name}"
        print(f"1. FR-005 multi-role recording OK ({ws_files})")

        # Start persistent zygote with --warmset-dir, --overlay-dir, --hotswap-on-stale, --control
        sock = tmp / "zygote.sock"
        zproc = subprocess.Popen(
            [
                str(launcher),
                "zygote",
                "--manifest",
                str(manifest),
                "--socket",
                str(sock),
                "--warmset-dir",
                str(ws_dir),
                "--overlay-dir",
                str(ov_dir),
                "--virtual-exe",
                str(launcher),
                "--hotswap-on-stale",
                "--control",
                "--share-subproc-zygote",
                "--verbose",
            ],
            env=make_env(),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        wait_for_socket(sock, zproc)

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1, expected_roles=["zygote"])
        z_desc = next(p for p in procs if int(p["pid"]) == zproc.pid)
        z_ctrl_sock = z_desc["socket_path"]
        assert len(list(Path(f"/proc/{zproc.pid}/task").iterdir())) == 1

        client_env = make_env()
        client_env["LLVMVM_TEST_ZYGOTE_SOCK"] = str(sock)
        client_env["LLVMVM_SUBPROC_ZYGOTE_SOCK"] = str(sock)
        client_env["LLVMVM_OBJ_OVERLAY_DIR"] = str(ov_dir)

        # Verify all merged roles execute via the persistent zygote.
        r_br = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=client_env).stdout)
        r_ut = parse_kv(tc.run_cmd([str(launcher), "--type=utility"], env=client_env).stdout)
        r_re = parse_kv(tc.run_cmd([str(launcher), "--type=renderer"], env=client_env).stdout)
        assert int(r_br["ppid"]) == zproc.pid and r_br["common"] == "105" and r_br["thin"] == "305", r_br
        assert int(r_ut["ppid"]) == zproc.pid and r_ut["role"] == "77", r_ut
        assert int(r_re["ppid"]) == zproc.pid and r_re["role"] == "88", r_re
        print("2. FR-005 --warmset-dir merged preload across browser/utility/renderer OK")

        # ------------------------------------------------------------------
        # 2. FR-006b: Isolated Object Overlay (direct .o, thin-archive .o, -g0,
        #    back-dated mtime ObjectCache safety, non-preloaded unittest, & pruning)
        # ------------------------------------------------------------------
        base_common_sha = file_sha256(common_o)
        base_thin_sha = file_sha256(thin_o)
        base_ut_sha = file_sha256(ut_o)

        # 2a. Base -> Overlay appears (direct .o compiled with -g0 AND thin archive member .o)
        write_common(200)
        ov_common = ov_dir / "common.o"
        tc.compile_cxx_bitcode(tmp / "common.cc", ov_common, extra_flags=["-g0"])
        # Intentionally back-date overlay mtime OLDER than manifest to verify ObjectCache
        # never serves base manifest SHA when an overlay file exists!
        old_ts = manifest.stat().st_mtime - 60.0
        os.utime(ov_common, (old_ts, old_ts))

        write_thin_mod(400)
        ov_thin = ov_dir / "sub" / "thin_mod.o"
        tc.compile_cxx_bitcode(tmp / "thin_mod.cc", ov_thin)

        assert file_sha256(common_o) == base_common_sha, "base common.o must remain untouched"
        assert file_sha256(thin_o) == base_thin_sha, "base thin_mod.o must remain untouched"

        # Persistent zygote auto-hotswaps both overlay files on the SAME PID!
        r_ov1 = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=client_env).stdout)
        assert int(r_ov1["ppid"]) == zproc.pid, r_ov1
        assert r_ov1["common"] == "205" and r_ov1["thin"] == "405", r_ov1

        # Local non-zygote run with LLVMVM_OBJ_OVERLAY_DIR also picks up back-dated overlay!
        local_env = make_env()
        local_env["LLVMVM_TEST_ZYGOTE"] = "0"
        local_env["LLVMVM_OBJ_OVERLAY_DIR"] = str(ov_dir)
        r_loc = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=local_env).stdout)
        assert int(r_loc["ppid"]) != zproc.pid and r_loc["common"] == "205" and r_loc["thin"] == "405", r_loc

        # 2b. Overlay modified in-place -> auto-hotswap gen 3
        mt_ov = ov_common.stat().st_mtime_ns
        write_common(250)
        tc.compile_cxx_bitcode(tmp / "common.cc", ov_common, extra_flags=["-g0"])
        ensure_newer_present(ov_common, mt_ov)
        r_ov2 = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=client_env).stdout)
        assert int(r_ov2["ppid"]) == zproc.pid and r_ov2["common"] == "255", r_ov2

        # 2c. Non-preloaded *_unittest.o written to overlay -> lazily loaded on same zygote PID
        write_sample_unittest(44)
        ov_ut = ov_dir / "sample_unittest.o"
        tc.compile_cxx_bitcode(tmp / "sample_unittest.cc", ov_ut)
        assert file_sha256(ut_o) == base_ut_sha, "base sample_unittest.o must remain untouched"
        r_ov_ut = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=client_env).stdout)
        assert int(r_ov_ut["ppid"]) == zproc.pid and r_ov_ut["ut"] == "44", r_ov_ut

        # 2d. Overlay pruned / deleted (and base common.o rebuilt) -> zygote auto-hotswaps back to base!
        mt_base_c = common_o.stat().st_mtime_ns
        write_common(175)
        tc.compile_cxx_bitcode(tmp / "common.cc", common_o)
        ensure_newer_present(common_o, mt_base_c)
        ov_common.unlink()
        ov_thin.unlink()
        ov_ut.unlink()

        r_reverted = parse_kv(tc.run_cmd([str(launcher), "--single-process-tests"], env=client_env).stdout)
        assert int(r_reverted["ppid"]) == zproc.pid, r_reverted
        assert r_reverted["common"] == "180", f"expected rebuilt base common=180, got {r_reverted}"
        assert r_reverted["thin"] == "305", f"expected base thin=305 after overlay unlink, got {r_reverted}"
        assert r_reverted["ut"] == "11", f"expected base ut=11 after overlay unlink, got {r_reverted}"
        assert file_sha256(thin_o) == base_thin_sha and file_sha256(ut_o) == base_ut_sha
        print("3. FR-006b overlay (direct -g0, thin archive, back-dated cache safety, unittest, prune-revert) OK")

        # ------------------------------------------------------------------
        # 3. FR-007a: Incremental warmset growth via passive `preload_warmset` RPC
        # ------------------------------------------------------------------
        # Absorb `cold_extra.o#0` into the running zygote via JSON-RPC without restarting!
        rpc1 = tc.send_jsonrpc(
            z_ctrl_sock,
            "preload_warmset",
            {"modules": ["cold_extra.o#0"], "symbols": ["cold_extra_val"]},
        )
        assert "result" in rpc1 and rpc1["result"].get("ok") is True, rpc1
        assert rpc1["result"]["matched_modules"] == 1, rpc1
        assert rpc1["result"]["materialized_modules"] == 1, rpc1
        assert rpc1["result"]["linked_modules"] >= 1, rpc1
        assert rpc1["result"]["skipped_errors"] == 0, rpc1
        assert len(list(Path(f"/proc/{zproc.pid}/task").iterdir())) == 1

        # Second identical call must be 100% idempotent (0 re-materializations, 0 errors).
        rpc2 = tc.send_jsonrpc(
            z_ctrl_sock,
            "preload_warmset",
            {"modules": ["cold_extra.o#0"], "symbols": ["cold_extra_val"]},
        )
        assert "result" in rpc2 and rpc2["result"].get("ok") is True, rpc2
        assert rpc2["result"]["materialized_modules"] == 0, rpc2
        assert rpc2["result"]["skipped_errors"] == 0, rpc2

        # Run test using newly preloaded cold_extra.o on same zygote PID.
        r_cold1 = parse_kv(
            tc.run_cmd([str(launcher), "--single-process-tests", "--use-cold"], env=client_env).stdout
        )
        assert int(r_cold1["ppid"]) == zproc.pid and r_cold1["cold"] == "505", r_cold1

        # Editing cold_extra.cc into overlay MUST now auto-hotswap in-place too (proving
        # incremental preload registered it in preloaded_files_ with overlay tracking!).
        write_cold_extra(650)
        ov_cold = ov_dir / "cold_extra.o"
        tc.compile_cxx_bitcode(tmp / "cold_extra.cc", ov_cold)
        r_cold2 = parse_kv(
            tc.run_cmd([str(launcher), "--single-process-tests", "--use-cold"], env=client_env).stdout
        )
        assert int(r_cold2["ppid"]) == zproc.pid and r_cold2["cold"] == "655", r_cold2

        # Also verify `preload_warmset` accepting `dir` param AND live `llvmvm-ctl warmset-preload` CLI.
        rpc_dir = tc.send_jsonrpc(z_ctrl_sock, "preload_warmset", {"dir": str(ws_dir)})
        assert "result" in rpc_dir and rpc_dir["result"].get("ok") is True, rpc_dir
        assert rpc_dir["result"]["skipped_errors"] == 0, rpc_dir

        extra_ws_file = tc.write_text(
            tmp / "extra_cli.warmset", "LLVMWS01\nM cold_extra.o#0\nS cold_extra_val\n"
        )
        ctl_res = tc.run_cmd(
            [
                str(bins.llvmvm_ctl),
                "warmset-preload",
                "--control-dir",
                str(ctrl_dir / "llvmvm"),
                "--json",
                str(zproc.pid),
                str(extra_ws_file),
            ],
            env=make_env(),
        )
        ctl_json = tc.parse_json_from_output(ctl_res.stdout)
        assert isinstance(ctl_json, dict) and ctl_json.get("ok") is True, ctl_res.stdout
        assert ctl_json.get("matched_modules") == 1 and ctl_json.get("skipped_errors") == 0, ctl_json
        print("4. FR-007a incremental preload_warmset RPC + llvmvm-ctl warmset-preload CLI OK")

        # Clean shutdown
        zproc.terminate()
        assert zproc.wait(timeout=5) == 0
        assert not sock.exists()
        print("PASS: m3_overlay_and_warmset (FR-005 + FR-006b + FR-007a verified)")
        return 0
    finally:
        if zproc is not None and zproc.poll() is None:
            try:
                zproc.kill()
                zproc.wait(timeout=2)
            except Exception:
                pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
