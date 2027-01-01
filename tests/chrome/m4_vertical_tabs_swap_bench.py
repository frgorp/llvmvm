#!/usr/bin/env python3
"""M4 Regression: Sequential 3-TU + atomic parallel compile-and-swap stability & latency gate on Chromium Views TUs."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, List

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc

TARGETS = [
    (
        "chrome/browser/ui/views/tabs/vertical/vertical_tab_strip_top_container.cc",
        "obj/chrome/browser/ui/views/tabs/vertical/impl/vertical_tab_strip_top_container.o",
    ),
    (
        "chrome/browser/ui/views/frame/vertical_tab_strip_region_view.cc",
        "obj/chrome/browser/ui/ui/vertical_tab_strip_region_view.o",
    ),
    (
        "chrome/browser/ui/views/frame/layout/browser_view_tabbed_layout_impl.cc",
        "obj/chrome/browser/ui/ui/browser_view_tabbed_layout_impl.o",
    ),
]


def ctl_json(ctl: Path, args: List[str], env: Dict[str, str], timeout: float = 120.0) -> Any:
    res = tc.run_cmd([str(ctl), *args, "--json"], env=env, timeout=timeout)
    return json.loads(res.stdout)


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify sequential 3-TU & parallel compile-and-swap latency on live Chrome Views TUs")
    ap.add_argument("--build-dir", default=None)
    ap.add_argument("--chromium-src", default=str(tc.CHROMIUM_SRC))
    ap.add_argument("--out-dir", default=str(tc.CHROMIUM_OUT_LLVMVM))
    ap.add_argument("--max-swap-ms", type=float, default=2000.0)
    ap.add_argument("--max-warm-cas-s", type=float, default=10.0)
    args = ap.parse_args()

    bins = tc.locate_build_bins(args.build_dir, need_vm=False, need_index=False)
    cr_src = Path(args.chromium_src).resolve()
    out_dir = Path(args.out_dir).resolve()
    launcher = out_dir / "chrome-vm"
    if not launcher.is_file() or not Path(str(launcher) + ".llvmvm.manifest").is_file():
        print(f"SKIP: {launcher} or manifest not present.")
        return 0
    for cc_rel, obj_rel in TARGETS:
        if not (cr_src / cc_rel).is_file() or not (out_dir / obj_rel).is_file():
            print(f"SKIP: Missing {cc_rel} or {obj_rel}")
            return 0

    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m4_vtabs_"))
    proc = None
    try:
        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id=f"m4-vtabs-{os.getpid()}")
        user_data = tmp / "profile"
        user_data.mkdir()
        stderr_log = tmp / "chrome.stderr"

        merged_env = os.environ.copy()
        merged_env.update(env)
        merged_env.setdefault("LLVMVM_COMPILE_THREADS", "8")

        cmd = [
            "xvfb-run", "-a", "-s", "-screen 0 1280x800x24",
            str(launcher),
            "--no-sandbox",
            "--disable-gpu",
            "--enable-features=VerticalTabs",
            "--disable-background-networking",
            "--no-first-run",
            "--no-default-browser-check",
            "--window-size=1280,800",
            f"--user-data-dir={user_data}",
            "--remote-debugging-port=0",
            "about:blank",
        ]
        t0 = time.monotonic()
        with open(stderr_log, "w", encoding="utf-8") as errf:
            proc = subprocess.Popen(
                cmd,
                cwd=str(out_dir),
                env=merged_env,
                stdout=subprocess.PIPE,
                stderr=errf,
                start_new_session=True,
            )

        # Wait for DevToolsActivePort + browser process registration
        port_file = user_data / "DevToolsActivePort"
        port = None
        for _ in range(90):
            if proc.poll() is not None:
                raise RuntimeError(f"chrome-vm exited early rc={proc.returncode}")
            if port_file.is_file():
                port = int(port_file.read_text().strip().splitlines()[0])
                break
            time.sleep(1.0)
        assert port is not None, "Timed out waiting for DevToolsActivePort"
        boot_s = time.monotonic() - t0

        # Ensure CDP /json/list answers and give browser UI a moment to construct VerticalTabs views
        for _ in range(30):
            try:
                urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=15).read()
                break
            except Exception:
                time.sleep(1.0)
        time.sleep(2.0)

        ps = ctl_json(bins.llvmvm_ctl, ["ps", "--session", sid], env)
        browsers = sorted(
            [p for p in ps if p["role"] == "browser"],
            key=lambda p: p["loaded_modules"],
            reverse=True,
        )
        assert browsers, f"No browser process found in ps: {ps}"
        browser_pid = browsers[0]["pid"]
        print(f"Booted chrome-vm in {boot_s:.2f}s (browser pid={browser_pid}, mods={browsers[0]['loaded_modules']}, total_procs={len(ps)})")

        # 1. Sequential 3-TU direct .o swap (re-swap unmodified .o copies without editing chromium/src!)
        for idx, (_, obj_rel) in enumerate(TARGETS, start=1):
            mod_id = f"{obj_rel}#0"
            obj_abs = out_dir / obj_rel
            snap = tmp / f"snap_{idx}_{obj_abs.name}"
            shutil.copy2(obj_abs, snap)
            ts = time.monotonic()
            res = ctl_json(
                bins.llvmvm_ctl,
                ["swap", "--session", sid, "--pid", str(browser_pid),
                 "--module", mod_id, "--sub-module", "0", str(snap)],
                env,
            )
            wall_ms = (time.monotonic() - ts) * 1000.0
            entry = res[0] if isinstance(res, list) else res
            timings = entry.get("timings_ms", {})
            print(f"Seq swap {idx}/3 ({obj_abs.name}): wall={wall_ms:.1f}ms ok={entry.get('ok')} epoch={entry.get('new_epoch')} syms={len(entry.get('swapped_symbols', []))} timings={timings}")
            assert entry.get("ok") is True, f"Sequential swap {mod_id} failed: {entry}"
            assert entry.get("new_epoch") == idx, f"Expected epoch={idx}, got {entry.get('new_epoch')}"
            assert wall_ms <= args.max_swap_ms, f"Sequential swap {mod_id} too slow: {wall_ms:.1f}ms > {args.max_swap_ms}ms"

        # 2. Atomic 3-TU parallel compile-and-swap (warm PCH, zero edits to chromium/src!)
        cc_args = [str(cr_src / cc_rel) for cc_rel, _ in TARGETS]
        tc0 = time.monotonic()
        cas_res = ctl_json(
            bins.llvmvm_ctl,
            ["compile-and-swap", "--session", sid, "--pid", str(browser_pid),
             "--out-dir", str(out_dir), *cc_args],
            env,
            timeout=120.0,
        )
        cas_wall = time.monotonic() - tc0
        print(f"Atomic 3-TU compile-and-swap (run 1): wall={cas_wall:.2f}s compile_ms={cas_res.get('compile_ms')}")
        # If PCH was cold on run 1, run once more to measure warm PCH hit
        files_info = cas_res.get("files", [])
        if any(f.get("pch") != "hit" for f in files_info):
            tc1 = time.monotonic()
            cas_res2 = ctl_json(
                bins.llvmvm_ctl,
                ["compile-and-swap", "--session", sid, "--pid", str(browser_pid),
                 "--out-dir", str(out_dir), *cc_args],
                env,
                timeout=120.0,
            )
            cas_warm_wall = time.monotonic() - tc1
            print(f"Atomic 3-TU compile-and-swap (warm PCH): wall={cas_warm_wall:.2f}s compile_ms={cas_res2.get('compile_ms')}")
            assert all(f.get("pch") == "hit" for f in cas_res2.get("files", [])), f"Expected all PCH hits: {cas_res2.get('files')}"
            assert cas_warm_wall <= args.max_warm_cas_s, f"Warm 3-TU compile-and-swap too slow: {cas_warm_wall:.2f}s"
            expected_epoch = 5
        else:
            assert cas_wall <= args.max_warm_cas_s, f"Warm 3-TU compile-and-swap too slow: {cas_wall:.2f}s"
            expected_epoch = 4

        # 3. O(1) rollback of all 3 modules back to gen 1
        for _, obj_rel in TARGETS:
            mod_id = f"{obj_rel}#0"
            trb = time.monotonic()
            rb = ctl_json(
                bins.llvmvm_ctl,
                ["rollback", "--session", sid, "--pid", str(browser_pid), mod_id, "1"],
                env,
            )
            rb_ms = (time.monotonic() - trb) * 1000.0
            entry = rb[0] if isinstance(rb, list) else rb
            print(f"Rollback ({Path(obj_rel).name}): {rb_ms:.1f}ms ok={entry.get('ok')} epoch={entry.get('new_epoch')}")
            assert entry.get("ok") is True, f"Rollback {mod_id} failed: {entry}"

        # 4. Verify browser PID is still alive, epoch incremented, and zero crash lines in stderr
        assert proc.poll() is None, "chrome-vm crashed during swap/rollback sequence!"
        ps_after = ctl_json(bins.llvmvm_ctl, ["ps", "--session", sid], env)
        b_after = [p for p in ps_after if p["pid"] == browser_pid]
        assert len(b_after) == 1, f"Browser PID {browser_pid} vanished! ps={ps_after}"
        assert b_after[0]["epoch"] >= expected_epoch + 3, f"Unexpected final epoch: {b_after[0]}"

        err_text = stderr_log.read_text(encoding="utf-8", errors="replace")
        crash_lines = [
            ln for ln in err_text.splitlines()
            if any(tok in ln for tok in ("SIGILL", "ILL_ILLOPN", "SIGSEGV", "double free", "FATAL:"))
        ]
        assert not crash_lines, f"Detected crash/fatal lines in Chrome stderr:\n" + "\n".join(crash_lines[:10])

        print(f"PASS: m4_vertical_tabs_swap_bench (browser pid={browser_pid}, 0 crashes, final epoch={b_after[0]['epoch']})")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            proc.wait(timeout=10)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
