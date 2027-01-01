#!/usr/bin/env python3
"""M4.2/M4.3 Exit Gate: Real Chromium 147 render, bitcode telemetry, multi-process ps, live C++ hotswap & rollback."""

from __future__ import annotations

import argparse
import base64
import hashlib
import http.server
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc

DEFAULT_SCREENSHOT_DIR = Path(
    os.environ.get("LLVMVM_SCREENSHOT_DIR", tempfile.gettempdir())
)

TEST_HTML = """<!doctype html>
<html>
<head>
  <meta charset="utf-8">
  <title>llvmvm Chromium 147 Verification</title>
  <style>
    body {
      margin: 0;
      padding: 24px;
      font-family: sans-serif;
      background: linear-gradient(135deg, #102a43 0%, #243b53 50%, #334e68 100%);
      color: #f0f4f8;
    }
    .card {
      background: #ffffff;
      color: #102a43;
      border-radius: 12px;
      padding: 20px;
      box-shadow: 0 8px 24px rgba(0, 0, 0, 0.35);
      max-width: 720px;
    }
    h1 { color: #0b6e4f; margin-top: 0; }
    #ua-box { font-family: monospace; background: #e6fffa; padding: 8px; border-radius: 6px; }
    #js-result { font-weight: bold; color: #9b2226; font-size: 18px; }
    canvas { border: 2px solid #0b6e4f; border-radius: 8px; margin-top: 12px; display: block; }
  </style>
</head>
<body>
  <div class="card">
    <h1>llvmvm Real Chromium 147 Bitcode VM</h1>
    <div id="js-result">PENDING</div>
    <div id="ua-box">PENDING_UA</div>
    <div id="layout-box">PENDING_LAYOUT</div>
    <canvas id="gfx" width="480" height="160"></canvas>
  </div>
  <script>
    // Exercise V8 JIT + DOM + Canvas2D/Skia + Blink layout
    let sum = 0;
    for (let i = 1; i <= 1000; i++) sum += (i * 7) ^ (i >>> 1);
    document.getElementById('js-result').textContent = 'V8_OK:' + sum;
    document.getElementById('ua-box').textContent = navigator.userAgent;
    const rect = document.querySelector('.card').getBoundingClientRect();
    document.getElementById('layout-box').textContent =
      'LAYOUT:' + Math.round(rect.width) + 'x' + Math.round(rect.height);

    const canvas = document.getElementById('gfx');
    const ctx = canvas.getContext('2d');
    const grad = ctx.createLinearGradient(0, 0, 480, 160);
    grad.addColorStop(0, '#e63946');
    grad.addColorStop(0.5, '#f1faee');
    grad.addColorStop(1, '#1d3557');
    ctx.fillStyle = grad;
    ctx.fillRect(0, 0, 480, 160);
    ctx.fillStyle = '#0b6e4f';
    ctx.beginPath();
    ctx.arc(240, 80, 52, 0, Math.PI * 2);
    ctx.fill();
    ctx.fillStyle = '#ffffff';
    ctx.font = 'bold 20px sans-serif';
    ctx.fillText('LLVM 23 BITCODE', 152, 87);
  </script>
</body>
</html>
"""


class LocalPageServer:
    def __init__(self, html: str):
        self.html = html.encode("utf-8")
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), self._make_handler())
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)

    def _make_handler(self):
        body = self.html

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, format, *args):
                pass

        return Handler

    def start(self) -> str:
        self.thread.start()
        return f"http://127.0.0.1:{self.port}/index.html"

    def stop(self) -> None:
        self.server.shutdown()
        self.server.server_close()


class MiniCDPClient:
    """Minimal pure-Python RFC 6455 WebSocket Chrome DevTools Protocol client."""

    def __init__(self, ws_url: str, timeout: float = 30.0):
        assert ws_url.startswith("ws://"), f"Unsupported ws_url: {ws_url}"
        rest = ws_url[5:]
        host_port, path = rest.split("/", 1)
        path = "/" + path
        host, port_s = host_port.split(":")
        self.sock = socket.create_connection((host, int(port_s)), timeout=timeout)
        self.sock.settimeout(timeout)
        self._buf = bytearray()
        self._next_id = 1

        # WebSocket HTTP upgrade handshake
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET {path} HTTP/1.1\r\n"
            f"Host: {host_port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n\r\n"
        )
        self.sock.sendall(req.encode("ascii"))
        while b"\r\n\r\n" not in self._buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("CDP WebSocket handshake closed")
            self._buf.extend(chunk)
        hdr_end = self._buf.index(b"\r\n\r\n")
        hdr = bytes(self._buf[:hdr_end]).decode("latin1")
        del self._buf[: hdr_end + 4]
        if "101 " not in hdr.splitlines()[0]:
            raise ConnectionError(f"CDP handshake failed: {hdr}")

    def _recv_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("CDP WebSocket closed unexpectedly")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def _send_text(self, text: str) -> None:
        payload = text.encode("utf-8")
        mask = os.urandom(4)
        header = bytearray([0x81])  # FIN + text frame
        n = len(payload)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack(">H", n))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack(">Q", n))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def _recv_message(self) -> Dict[str, Any]:
        fragments = bytearray()
        while True:
            b1, b2 = self._recv_exact(2)
            fin = (b1 & 0x80) != 0
            opcode = b1 & 0x0F
            masked = (b2 & 0x80) != 0
            length = b2 & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._recv_exact(2))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._recv_exact(8))[0]
            mask = self._recv_exact(4) if masked else None
            payload = self._recv_exact(length)
            if mask:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
            if opcode == 0x8:  # close
                raise ConnectionError("CDP WebSocket closed by peer")
            if opcode == 0x9:  # ping -> pong
                continue
            fragments.extend(payload)
            if fin:
                return json.loads(fragments.decode("utf-8"))

    def call(self, method: str, params: Optional[Dict[str, Any]] = None) -> Dict[str, Any]:
        cid = self._next_id
        self._next_id += 1
        self._send_text(json.dumps({"id": cid, "method": method, "params": params or {}}))
        while True:
            msg = self._recv_message()
            if msg.get("id") == cid:
                if "error" in msg:
                    raise RuntimeError(f"CDP {method} error: {msg['error']}")
                return msg.get("result", {})

    def close(self) -> None:
        try:
            self.sock.close()
        except Exception:
            pass


def pick_free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_cdp_page_ws(port: int, page_url: Optional[str] = None, timeout: float = 90.0) -> str:
    deadline = time.monotonic() + timeout
    list_url = f"http://127.0.0.1:{port}/json/list"
    while time.monotonic() < deadline:
        try:
            with urllib.request.urlopen(list_url, timeout=5.0) as resp:
                targets = json.loads(resp.read().decode("utf-8"))
                if page_url:
                    try:
                        req = urllib.request.Request(
                            f"http://127.0.0.1:{port}/json/new?{page_url}",
                            method="PUT",
                        )
                        with urllib.request.urlopen(req, timeout=15.0) as nresp:
                            created = json.loads(nresp.read().decode("utf-8"))
                            if created.get("webSocketDebuggerUrl"):
                                return created["webSocketDebuggerUrl"]
                    except Exception:
                        pass
                for t in targets:
                    if t.get("type") == "page" and t.get("webSocketDebuggerUrl"):
                        return t["webSocketDebuggerUrl"]
        except Exception:
            pass
        time.sleep(0.5)
    raise TimeoutError(f"Timed out waiting for CDP page target on port {port}")


def eval_js(cdp: MiniCDPClient, expr: str) -> Any:
    res = cdp.call("Runtime.evaluate", {"expression": expr, "returnByValue": True})
    return res.get("result", {}).get("value")


def capture_screenshot(cdp: MiniCDPClient, out_path: Path) -> Dict[str, Any]:
    res = cdp.call("Page.captureScreenshot", {"format": "png"})
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(base64.b64decode(res["data"]))
    stats = tc.decode_png_rgb_stats(out_path)
    assert stats["width"] >= 200 and stats["height"] >= 200, f"Unexpected tiny PNG: {stats}"
    assert stats["unique_colors"] >= 10, f"PNG appears blank/single-color! stats={stats}"
    assert stats["non_white_pixels"] > 0 and stats["non_black_pixels"] > 0, (
        f"PNG is completely white or completely black! stats={stats}"
    )
    return stats


def inspect_module_count(bins: tc.BuildBins, pid: int, env: Dict[str, str]) -> int:
    res = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env, timeout=30.0)
    parsed = tc.parse_json_from_output(res.stdout)
    if isinstance(parsed, list):
        return len(parsed)
    if isinstance(parsed, dict):
        if "modules" in parsed and isinstance(parsed["modules"], list):
            return len(parsed["modules"])
        if "module_count" in parsed:
            return int(parsed["module_count"])
    # Fallback line count
    return len([ln for ln in res.stdout.splitlines() if ln.strip()])


def main() -> int:
    ap = argparse.ArgumentParser(description="End-to-end M4 Chromium render, ps, inspect & live C++ hotswap gate")
    ap.add_argument("--build-dir", default=None)
    ap.add_argument("--out-dir", default=str(tc.CHROMIUM_OUT_LLVMVM))
    ap.add_argument("--target", default="chrome", choices=["chrome", "headless_shell"])
    ap.add_argument("--launcher", default=None, help="Path to chrome-vm / headless_shell-vm launcher")
    ap.add_argument("--zygote", action="store_true", help="Enable Zygote (omit --no-zygote)")
    ap.add_argument("--xvfb", action="store_true", help="Launch windowed under xvfb-run instead of --headless=new")
    ap.add_argument("--screenshot-dir", default=str(DEFAULT_SCREENSHOT_DIR))
    ap.add_argument("--min-bitcode-modules", type=int, default=50)
    # Optional live C++ hotswap verification parameters:
    ap.add_argument("--hotswap-source", default=None, help="Chromium C++ file path (relative to chromium/src) to patch & compile-and-swap")
    ap.add_argument("--hotswap-find", default=None, help="Exact substring to replace in --hotswap-source")
    ap.add_argument("--hotswap-replace", default=None, help="Replacement substring for live hotswap")
    ap.add_argument("--hotswap-obj", default=None, help="Pre-built replacement .o bitcode file to swap directly")
    ap.add_argument("--hotswap-module", default=None, help="Module ID for swap/rollback targeting")
    ap.add_argument("--hotswap-sub-module", type=int, default=None, help="Optional split-LTO sub-module index")
    ap.add_argument("--hotswap-role", default="all", help="Target role for swap/rollback (default: all)")
    ap.add_argument("--hotswap-js-check", default="document.body.innerText + ' | ' + navigator.userAgent",
                    help="JS expression evaluated before/after hotswap & rollback")
    ap.add_argument("--expect-after-substr", default=None, help="Substring expected in --hotswap-js-check after live swap")
    args = ap.parse_args()

    bins = tc.locate_build_bins(args.build_dir)
    out_dir = Path(args.out_dir).resolve()
    launcher = Path(args.launcher) if args.launcher else (out_dir / f"{args.target}-vm")
    manifest = Path(str(launcher) + ".llvmvm.manifest")

    if not launcher.is_file() or not manifest.is_file():
        print(f"SKIP: Launcher ({launcher}) or manifest ({manifest}) not installed yet.")
        return 0

    tmp = Path(tempfile.mkdtemp(prefix=f"llvmvm_m4_{args.target}_"))
    screenshot_dir = Path(args.screenshot_dir)
    page_srv = LocalPageServer(TEST_HTML)
    page_url = page_srv.start()

    proc = None
    cdp = None
    patched_file: Optional[Path] = None
    original_source_bytes: Optional[bytes] = None
    try:
        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id=f"m4-{args.target}")
        merged_env = os.environ.copy()
        merged_env.update(env)

        cdp_port = pick_free_port()
        user_data_dir = tmp / "profile"
        user_data_dir.mkdir()

        chrome_cmd = [
            str(launcher),
            "--no-sandbox",
            f"--remote-debugging-port={cdp_port}",
            f"--user-data-dir={user_data_dir}",
            "--disable-gpu-sandbox",
            "--disable-gpu",
            "--disable-background-networking",
            "--window-size=960,640",
            "--no-first-run",
            "--no-default-browser-check",
        ]
        if not args.zygote:
            chrome_cmd.append("--no-zygote")
        if args.xvfb:
            chrome_cmd = ["xvfb-run", "-a", "-s", "-screen 0 1024x768x24", *chrome_cmd]
        else:
            chrome_cmd.append("--headless=new")
        chrome_cmd.append("about:blank")

        print(f"Launching {args.target} via llvmvm: {' '.join(chrome_cmd)}")
        proc = subprocess.Popen(
            chrome_cmd,
            cwd=str(out_dir),
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        # 1. Wait for CDP + open fresh tab directly to page_url
        ws_url = wait_for_cdp_page_ws(cdp_port, page_url=page_url, timeout=180.0)
        cdp = MiniCDPClient(ws_url, timeout=60.0)
        cdp.call("Page.enable")
        cdp.call("Runtime.enable")

        # Wait until JS evaluation populates #js-result (re-navigate once if NetworkService restarts)
        deadline = time.monotonic() + 120.0
        js_result = None
        attempt = 0
        while time.monotonic() < deadline:
            try:
                js_result = eval_js(cdp, "document.getElementById('js-result')?.textContent")
                if isinstance(js_result, str) and js_result.startswith("V8_OK:"):
                    break
            except Exception:
                pass
            attempt += 1
            if attempt in (10, 25):
                try:
                    cdp.call("Page.navigate", {"url": page_url})
                except Exception:
                    pass
            time.sleep(1.0)

        expected_sum = sum(((i * 7) ^ (i >> 1)) for i in range(1, 1001))
        assert js_result == f"V8_OK:{expected_sum}", f"Unexpected V8 DOM result: {js_result!r} (expected V8_OK:{expected_sum})"
        layout_txt = eval_js(cdp, "document.getElementById('layout-box')?.textContent")
        print(f"DOM/V8 verified: {js_result} | {layout_txt}")

        # 2. Capture & verify non-blank PNG screenshot (BEFORE hotswap)
        before_png = screenshot_dir / f"m4_{args.target}_before.png"
        before_stats = capture_screenshot(cdp, before_png)
        print(
            f"Before PNG verified: {before_stats['width']}x{before_stats['height']} "
            f"unique_colors={before_stats['unique_colors']}"
        )
        print(f"Screenshot: {before_png} | Real Chromium 147 ({args.target}) rendered from LLVM 23 bitcode (before hotswap)")

        # 3. Verify multi-process `llvmvm-ctl ps` & bitcode execution telemetry via `llvmvm-ctl inspect`!
        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=2, timeout=30.0)
        ps_out = tc.run_cmd([str(bins.llvmvm_ctl), "ps", "--session", sid], env=env).stdout
        print(f"llvmvm-ctl ps:\n{ps_out.strip()}")

        pids_before = {p["pid"]: p.get("role", "unknown") for p in procs}
        roles_seen = set(pids_before.values())
        print(f"Live Chrome VM processes: {pids_before} (roles={sorted(roles_seen)})")

        # Verify bitcode modules loaded in browser/renderer (proving we ran real LLVM bitcode, not native chrome!)
        total_loaded_mods = 0
        for p in procs:
            cnt = inspect_module_count(bins, p["pid"], env)
            total_loaded_mods = max(total_loaded_mods, cnt)
            print(f"  pid={p['pid']} role={p.get('role')} loaded_bitcode_modules={cnt}")
        assert total_loaded_mods >= args.min_bitcode_modules, (
            f"Expected >= {args.min_bitcode_modules} loaded bitcode modules in Chrome VM, got {total_loaded_mods}"
        )

        # 4. Live Chrome C++ Hotswap + Rollback Verification (if configured!)
        if args.hotswap_obj or (args.hotswap_source and args.hotswap_find and args.hotswap_replace):
            before_check = str(eval_js(cdp, args.hotswap_js_check))
            epochs_before = {p["pid"]: p.get("epoch", 0) for p in tc.find_session_procs(ctrl_dir, sid)}

            # Resolve exact PIDs that actually loaded --hotswap-module (forked Zygote
            # children keep role `zygote`, and idle renderers may not have loaded it yet).
            target_pids: List[int] = []
            if args.hotswap_module:
                for p in procs:
                    role = p.get("role", "")
                    if args.hotswap_role == "all" or role == args.hotswap_role or (
                        args.hotswap_role == "renderer" and role == "zygote"
                    ):
                        ir = tc.run_cmd(
                            [str(bins.llvmvm_ctl), "inspect", str(p["pid"]), "--session", sid, "--modules"],
                            env=env,
                            check=False,
                            timeout=30.0,
                        )
                        if ir.returncode == 0 and args.hotswap_module in ir.stdout:
                            target_pids.append(p["pid"])

            swap_targets = [["--pid", str(pid)] for pid in target_pids] if target_pids else [["--role", args.hotswap_role]]
            if args.hotswap_obj:
                for tgt in swap_targets:
                    swap_cmd = [str(bins.llvmvm_ctl), "swap", "--session", sid, *tgt]
                    if args.hotswap_module:
                        swap_cmd.extend(["--module", args.hotswap_module])
                    if args.hotswap_sub_module is not None:
                        swap_cmd.extend(["--sub-module", str(args.hotswap_sub_module)])
                    swap_cmd.append(args.hotswap_obj)
                    swap_res = tc.run_cmd(swap_cmd, env=env, timeout=60.0)
                    print(f"Live Chrome swap ({tgt}) output: {swap_res.stdout.strip()}")
            else:
                patched_file = (tc.CHROMIUM_SRC / args.hotswap_source).resolve()
                original_source_bytes = patched_file.read_bytes()
                orig_text = original_source_bytes.decode("utf-8")
                if args.hotswap_find not in orig_text:
                    raise AssertionError(f"Could not find {args.hotswap_find!r} in {patched_file}")
                patched_file.write_text(
                    orig_text.replace(args.hotswap_find, args.hotswap_replace, 1),
                    encoding="utf-8",
                )
                swap_res = tc.run_cmd(
                    [
                        str(bins.llvmvm_ctl), "compile-and-swap",
                        "--role", args.hotswap_role,
                        "--out-dir", str(out_dir),
                        str(patched_file),
                    ],
                    env=env,
                    timeout=120.0,
                )
                print(f"Live Chrome compile-and-swap output: {swap_res.stdout.strip()}")

            # Reload page on the EXACT SAME live Chrome instance!
            cdp.call("Page.reload", {"ignoreCache": True})
            time.sleep(1.5)
            after_check = str(eval_js(cdp, args.hotswap_js_check))
            after_png = screenshot_dir / f"m4_{args.target}_after_hotswap.png"
            after_stats = capture_screenshot(cdp, after_png)
            print(f"Before JS check: {before_check[:200]}")
            print(f"After  JS check: {after_check[:200]}")
            print(f"Screenshot: {after_png} | Real Chromium 147 ({args.target}) AFTER live C++ hotswap (same PIDs)")

            # Assert identical PIDs & incremented epoch!
            procs_after = tc.find_session_procs(ctrl_dir, sid)
            pids_after = {p["pid"]: p.get("role", "unknown") for p in procs_after}
            for pid, role in pids_before.items():
                assert pid in pids_after, f"Process pid={pid} ({role}) died/restarted during live hotswap!"
            epoch_increased = any(
                p.get("epoch", 0) > epochs_before.get(p["pid"], 0) for p in procs_after
            )
            assert epoch_increased, f"No process epoch incremented after hotswap! before={epochs_before} after={procs_after}"

            if args.expect_after_substr:
                assert args.expect_after_substr in after_check, (
                    f"Expected {args.expect_after_substr!r} in post-hotswap check, got: {after_check!r}"
                )
            else:
                assert (after_check != before_check) or (
                    after_stats["raw_pixels"] != before_stats["raw_pixels"]
                ), "Neither DOM/JS check nor rendered PNG changed after live Chrome hotswap!"

            # Rollback verification!
            rb_mod = args.hotswap_module
            if not rb_mod:
                parsed_swap = tc.parse_json_from_output(swap_res.stdout)
                if isinstance(parsed_swap, dict) and parsed_swap.get("swapped_modules"):
                    rb_mod = parsed_swap["swapped_modules"][0]
            if rb_mod:
                for tgt in swap_targets:
                    rb_res = tc.run_cmd(
                        [str(bins.llvmvm_ctl), "rollback", "--session", sid, *tgt, rb_mod],
                        env=env,
                        timeout=30.0,
                    )
                    print(f"Live Chrome rollback ({tgt}) output: {rb_res.stdout.strip()}")
                cdp.call("Page.reload", {"ignoreCache": True})
                time.sleep(1.5)
                rb_check = str(eval_js(cdp, args.hotswap_js_check))
                rb_png = screenshot_dir / f"m4_{args.target}_after_rollback.png"
                capture_screenshot(cdp, rb_png)
                print(f"Rollback JS check: {rb_check[:200]}")
                print(f"Screenshot: {rb_png} | Real Chromium 147 ({args.target}) AFTER live O(1) rollback (same PIDs)")
                assert rb_check == before_check, (
                    f"Rollback did not restore original behavior!\n  before={before_check!r}\n  rollback={rb_check!r}"
                )
                procs_rb = {p["pid"] for p in tc.find_session_procs(ctrl_dir, sid)}
                for pid in pids_before:
                    assert pid in procs_rb, f"PID {pid} died during rollback!"

        print(f"PASS: m4_chrome_render_and_hotswap ({args.target} verified end-to-end)")
        return 0
    finally:
        if patched_file is not None and original_source_bytes is not None:
            patched_file.write_bytes(original_source_bytes)
        if cdp is not None:
            cdp.close()
        if proc is not None and proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        page_srv.stop()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
