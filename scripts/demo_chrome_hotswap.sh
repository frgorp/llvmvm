#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
CHROMIUM_SRC="${CHROMIUM_SRC:-$HOME/chromium/src}"
CHROMIUM_OUT_DIR="${CHROMIUM_OUT_DIR:-out/LlvmVm}"
OUT_DIR="${OUT_DIR:-$CHROMIUM_SRC/$CHROMIUM_OUT_DIR}"
CHROME_VM="${CHROME_VM:-$OUT_DIR/chrome-vm}"
LLVMVM_CTL="${LLVMVM_CTL:-$REPO_ROOT/build/src/tools/llvmvm-ctl}"
SHOT_DIR="${SHOT_DIR:-$REPO_ROOT/docs/screenshots}"
COMPILE_THREADS="${LLVMVM_COMPILE_THREADS:-8}"
EXTRA_CHROME_ARGS=()

for arg in "$@"; do
  case "$arg" in
    --no-zygote) EXTRA_CHROME_ARGS+=("--no-zygote") ;;
    --help|-h)
      echo "Usage: $0 [--no-zygote]"
      echo "Env: CHROMIUM_SRC, OUT_DIR, CHROME_VM, LLVMVM_CTL, SHOT_DIR, LLVMVM_COMPILE_THREADS"
      exit 0
      ;;
    *) echo "Unknown arg: $arg" >&2; exit 2 ;;
  esac
done

mkdir -p "$SHOT_DIR"
WORK_DIR="$(mktemp -d /tmp/llvmvm_hotswap_demo.XXXXXX)"
USER_DATA_DIR="$WORK_DIR/profile"
mkdir -p "$USER_DATA_DIR"
SESSION="chrome-hotswap-$$"
export LLVMVM_SESSION="$SESSION"
export LLVMVM_COMPILE_THREADS="$COMPILE_THREADS"

CHROME_PID=""
HTTP_PID=""
cleanup() {
  if [[ -n "$CHROME_PID" ]]; then
    kill -KILL -- "-$CHROME_PID" 2>/dev/null || kill -KILL "$CHROME_PID" 2>/dev/null || true
    wait "$CHROME_PID" 2>/dev/null || true
  fi
  if [[ -n "$HTTP_PID" ]]; then
    kill "$HTTP_PID" 2>/dev/null || true
    wait "$HTTP_PID" 2>/dev/null || true
  fi
  rm -rf "$WORK_DIR"
}
trap cleanup EXIT

# ----------------------------------------------------------------------------
# 1. Pre-compile patched navigator_id.cc into a standalone temp bitcode .o
#    (ZERO modifications to chromium/src!)
# ----------------------------------------------------------------------------
echo "=== [1/5] Compiling patched navigator_id.cc -> $WORK_DIR/navigator_id_v2.o (zero edits to chromium/src) ==="
ORIG_CC="$CHROMIUM_SRC/third_party/blink/renderer/core/frame/navigator_id.cc"
PATCHED_CC="$WORK_DIR/navigator_id_v2.cc"
PATCHED_O="$WORK_DIR/navigator_id_v2.o"
MOD_ID="obj/third_party/blink/renderer/core/core/navigator_id.o#0"

python3 - "$ORIG_CC" "$PATCHED_CC" "$OUT_DIR" "$PATCHED_O" <<'PY'
import os, re, shlex, subprocess, sys

orig_cc, patched_cc, out_dir, patched_o = sys.argv[1:5]
src = open(orig_cc, "r").read()
assert '"Netscape"' in src and '"Gecko"' in src and '"Mozilla"' in src, "Unexpected navigator_id.cc"
patched = (
    src.replace('return "Netscape";', 'return "Chromium-on-LLVMVM";')
       .replace('return "Gecko";', 'return "LLVMVM-Hotswapped-v2";')
       .replace('return "Mozilla";', 'return "LLVMVM";')
)
# Ensure #include finds navigator_id.h relative to chromium/src when compiled from /tmp.
open(patched_cc, "w").write(patched)

ninja_file = os.path.join(out_dir, "obj/third_party/blink/renderer/core/core.ninja")
vars_map = {}
for line in open(ninja_file, "r"):
    if " = " in line and not line.startswith(" ") and not line.startswith("#"):
        k, v = line.split(" = ", 1)
        vars_map[k.strip()] = v.rstrip("\n")

clang = os.path.join(os.path.dirname(os.path.dirname(out_dir)),
                     "third_party/llvm-build/Release+Asserts/bin/clang++")
args = [clang]
for var in ("defines", "include_dirs", "cflags", "cflags_cc", "module_deps_no_self"):
    if var in vars_map and vars_map[var]:
        args.extend(shlex.split(vars_map[var]))
args.extend(["-c", patched_cc, "-o", patched_o])

res = subprocess.run(args, cwd=out_dir, text=True, capture_output=True)
if res.returncode != 0:
    print(res.stdout, file=sys.stderr)
    print(res.stderr, file=sys.stderr)
    sys.exit(res.returncode)
print(f"Compiled {patched_o} ({os.path.getsize(patched_o)} bytes)")
PY

# ----------------------------------------------------------------------------
# 2. Start local HTTP dashboard + launch chrome-vm with CDP enabled
# ----------------------------------------------------------------------------
cat > "$WORK_DIR/index.html" <<'HTML'
<!doctype html>
<html>
<head>
<meta charset="utf-8">
<title>Chromium 147 on LLVMVM — Live C++ Hotswap</title>
<style>
  * { box-sizing: border-box; }
  body {
    margin: 0; font-family: system-ui, -apple-system, sans-serif;
    background: #0b1120; color: #f1f5f9; padding: 36px;
  }
  .card {
    max-width: 920px; margin: 0 auto; border-radius: 18px; padding: 32px;
    border: 2px solid #38bdf8;
    background: linear-gradient(135deg, #0f172a 0%, #1e293b 100%);
    box-shadow: 0 24px 60px rgba(0,0,0,0.45);
  }
  .card.swapped {
    border-color: #10b981;
    background: linear-gradient(135deg, #064e3b 0%, #0f172a 100%);
  }
  .badge {
    display: inline-block; padding: 6px 14px; border-radius: 999px;
    font-size: 13px; font-weight: 700; letter-spacing: 0.06em;
    background: #0284c7; color: #e0f2fe; margin-bottom: 16px;
  }
  .card.swapped .badge { background: #10b981; color: #052e16; }
  h1 { margin: 0 0 8px 0; font-size: 30px; }
  .sub { color: #94a3b8; margin: 0 0 24px 0; font-size: 15px; }
  .grid { display: grid; grid-template-columns: repeat(3, 1fr); gap: 16px; }
  .tile {
    background: rgba(15,23,42,0.75); border: 1px solid rgba(148,163,184,0.22);
    border-radius: 12px; padding: 18px;
  }
  .label { font-size: 12px; color: #94a3b8; text-transform: uppercase; letter-spacing: 0.08em; }
  .value { font-size: 20px; font-weight: 700; margin-top: 8px; color: #f8fafc; word-break: break-word; }
  .card.swapped .value { color: #6ee7b7; }
  .footer { margin-top: 22px; font-size: 13px; color: #94a3b8; display: flex; justify-content: space-between; }
</style>
</head>
<body>
  <div id="card" class="card">
    <div id="badge" class="badge">BASELINE GEN 1 (ORIGINAL BITCODE)</div>
    <h1>Chromium 147 Running on LLVMVM</h1>
    <p class="sub">Live Blink C++ hotswap target: <code>third_party/blink/renderer/core/frame/navigator_id.cc</code></p>
    <div class="grid">
      <div class="tile"><div class="label">navigator.appName</div><div id="appName" class="value"></div></div>
      <div class="tile"><div class="label">navigator.product</div><div id="product" class="value"></div></div>
      <div class="tile"><div class="label">navigator.appCodeName</div><div id="appCodeName" class="value"></div></div>
    </div>
    <div class="footer">
      <span id="platform"></span>
      <span id="meta"></span>
    </div>
  </div>
<script>
  function refresh() {
    const appName = navigator.appName;
    const product = navigator.product;
    const codeName = navigator.appCodeName;
    const swapped = (appName === "Chromium-on-LLVMVM");
    const card = document.getElementById("card");
    const badge = document.getElementById("badge");
    const params = new URLSearchParams(location.search);
    const phase = params.get("phase") || "baseline";
    if (swapped) {
      card.classList.add("swapped");
      badge.textContent = "HOTSWAPPED GEN 2 (LIVE C++ PATCH — SAME PID!)";
    } else if (phase === "rollback") {
      card.classList.remove("swapped");
      badge.textContent = "ROLLED BACK TO GEN 1 (O(1) ATOMIC — SAME PID!)";
    } else {
      card.classList.remove("swapped");
      badge.textContent = "BASELINE GEN 1 (ORIGINAL BITCODE)";
    }
    document.getElementById("appName").textContent = appName;
    document.getElementById("product").textContent = product;
    document.getElementById("appCodeName").textContent = codeName;
    document.getElementById("platform").textContent = "Platform: " + navigator.platform;
    document.getElementById("meta").textContent = "Evaluated at " + new Date().toISOString().slice(11, 23) + "Z";
    return { appName, product, codeName, platform: navigator.platform };
  }
  refresh();
</script>
</body>
</html>
HTML

PORT_FILE="$WORK_DIR/http_port.txt"
python3 - "$WORK_DIR" "$PORT_FILE" <<'PY' &
import functools, http.server, os, sys
root, pf = sys.argv[1], sys.argv[2]
handler = functools.partial(http.server.SimpleHTTPRequestHandler, directory=root)
class QuietHandler(http.server.SimpleHTTPRequestHandler):
    def __init__(self, *a, **kw):
        super().__init__(*a, directory=root, **kw)
    def log_message(self, fmt, *args):
        pass
srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), QuietHandler)
open(pf, "w").write(str(srv.server_address[1]))
srv.serve_forever()
PY
HTTP_PID=$!

for _ in $(seq 1 50); do
  [[ -s "$PORT_FILE" ]] && break
  sleep 0.1
done
HTTP_PORT="$(cat "$PORT_FILE")"
URL="http://127.0.0.1:${HTTP_PORT}/index.html"
echo "=== [2/5] Serving $URL (session=$SESSION, extra_args=${EXTRA_CHROME_ARGS[*]:-<zygote-enabled>}) ==="

# ----------------------------------------------------------------------------
# 3. Run full BEFORE -> HOTSWAP -> AFTER -> ROLLBACK flow via CDP + llvmvm-ctl
# ----------------------------------------------------------------------------
python3 - "$CHROME_VM" "$LLVMVM_CTL" "$USER_DATA_DIR" "$SESSION" "$URL" "$PATCHED_O" "$MOD_ID" "$SHOT_DIR" "$WORK_DIR" "${EXTRA_CHROME_ARGS[@]}" <<'PY'
import base64, json, os, signal, socket, struct, subprocess, sys, time, urllib.request

chrome_vm, ctl, user_dir, sess, url, patched_o, mod_id, shot_dir, work_dir = sys.argv[1:10]
extra_args = sys.argv[10:]

def cdp_ws_call(ws_url, method, params=None, msg_id=1, timeout=60):
    rest = ws_url[5:]
    hostport, path = rest.split("/", 1)
    host, port = hostport.split(":")
    s = socket.create_connection((host, int(port)), timeout=timeout)
    s.settimeout(timeout)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((
        f"GET /{path} HTTP/1.1\r\nHost: {hostport}\r\nUpgrade: websocket\r\n"
        f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
    ).encode())
    buf = b""
    while b"\r\n\r\n" not in buf:
        c = s.recv(4096)
        if not c: raise RuntimeError("EOF in WS handshake")
        buf += c
    _, extra = buf.split(b"\r\n\r\n", 1)
    payload = json.dumps({"id": msg_id, "method": method, "params": params or {}}).encode()
    mask = os.urandom(4)
    hdr = bytearray([0x81])
    n = len(payload)
    if n < 126: hdr.append(0x80 | n)
    elif n < 65536: hdr.append(0x80 | 126); hdr.extend(struct.pack("!H", n))
    else: hdr.append(0x80 | 127); hdr.extend(struct.pack("!Q", n))
    hdr.extend(mask)
    s.sendall(bytes(hdr) + bytes(b ^ mask[i & 3] for i, b in enumerate(payload)))
    data = bytearray(extra)
    def rx(k):
        while len(data) < k:
            c = s.recv(65536)
            if not c: raise RuntimeError("EOF in WS frame")
            data.extend(c)
        o = bytes(data[:k]); del data[:k]; return o
    while True:
        b1, b2 = rx(2); op = b1 & 0x0f; ln = b2 & 0x7f
        if ln == 126: ln = struct.unpack("!H", rx(2))[0]
        elif ln == 127: ln = struct.unpack("!Q", rx(8))[0]
        fr = rx(ln)
        if op == 1:
            m = json.loads(fr.decode())
            if m.get("id") == msg_id:
                s.close(); return m
        elif op == 9:
            s.sendall(b"\x8a\x80\x00\x00\x00\x00")

def ctl_json(args):
    res = subprocess.run([ctl] + args + ["--json"], text=True, capture_output=True)
    if res.returncode != 0:
        print(f"llvmvm-ctl FAILED (rc={res.returncode}): {args}", flush=True)
        if res.stdout: print("STDOUT:", res.stdout, flush=True)
        if res.stderr: print("STDERR:", res.stderr, flush=True)
        raise RuntimeError(f"llvmvm-ctl failed rc={res.returncode}")
    return json.loads(res.stdout)

def eval_refresh(ws, msg_id):
    r = cdp_ws_call(ws, "Runtime.evaluate",
                    {"expression": "refresh()", "returnByValue": True},
                    msg_id=msg_id, timeout=20)
    return r.get("result", {}).get("result", {}).get("value")

def set_phase_badge(ws, phase, msg_id):
    js = f"history.replaceState(null, '', '?phase={phase}'); refresh()"
    r = cdp_ws_call(ws, "Runtime.evaluate", {"expression": js, "returnByValue": True},
                    msg_id=msg_id, timeout=60)
    return r.get("result", {}).get("result", {}).get("value")

def save_shot(ws, path, msg_id):
    last = None
    for attempt in range(8):
        r = cdp_ws_call(ws, "Page.captureScreenshot", {"format": "png"}, msg_id=msg_id + attempt, timeout=60)
        if "result" in r and "data" in r["result"]:
            raw = base64.b64decode(r["result"]["data"])
            open(path, "wb").write(raw)
            print(f"Screenshot: {path} ({len(raw)} bytes)", flush=True)
            return
        last = r
        print(f"save_shot retry {attempt}: {str(r)[:200]}", flush=True)
        time.sleep(2)
    raise RuntimeError(f"Page.captureScreenshot failed: {last}")

cmd = [
    chrome_vm,
    "--no-sandbox", *extra_args, "--headless=new", "--disable-gpu",
    "--disable-background-networking", "--no-first-run", "--no-default-browser-check",
    "--window-size=1024,560",
    f"--user-data-dir={user_dir}",
    "--remote-debugging-port=0",
    "--enable-logging=stderr", "--v=0",
    "about:blank",
]
err_path = os.path.join(work_dir, "chrome.stderr")
errf = open(err_path, "w")
t0 = time.time()
p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errf, start_new_session=True)
try:
    port_file = os.path.join(user_dir, "DevToolsActivePort")
    port = None
    for _ in range(90):
        time.sleep(2)
        if p.poll() is not None:
            raise RuntimeError(f"chrome-vm exited early rc={p.returncode}")
        if os.path.exists(port_file):
            port = int(open(port_file).read().strip().splitlines()[0])
            print(f"[{time.time()-t0:.1f}s] CDP ready on port {port} (browser pid={p.pid})", flush=True)
            break
    if not port:
        raise RuntimeError("Timed out waiting for DevToolsActivePort")

    # Wait for CDP /json/list to respond, then open a fresh tab directly to url so any
    # initial NetworkService cold-start restart never stalls the initial navigation.
    for i in range(25):
        try:
            urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list", timeout=30).read()
            break
        except Exception:
            pass
        time.sleep(2)
    page = None
    for i in range(10):
        try:
            req = urllib.request.Request(f"http://127.0.0.1:{port}/json/new?{url}", method="PUT")
            page = json.loads(urllib.request.urlopen(req, timeout=30).read())
            if "webSocketDebuggerUrl" in page:
                break
        except Exception:
            pass
        time.sleep(3)
    if not page:
        raise RuntimeError("Timed out creating CDP page target")
    ws = page["webSocketDebuggerUrl"]
    print(f"[{time.time()-t0:.1f}s] Opened fresh tab {page.get('id')} -> {url}", flush=True)

    # Wait for baseline JS evaluation (re-navigate once if initial NetworkService restarted).
    before_val = None
    for i in range(45):
        try:
            val = eval_refresh(ws, 10 + i)
            print(f"[{time.time()-t0:.1f}s] eval[{i}]={val!r}", flush=True)
            if isinstance(val, dict) and val.get("appName") == "Netscape":
                before_val = val
                break
        except Exception as e:
            print(f"[{time.time()-t0:.1f}s] eval[{i}] err={e}", flush=True)
        if i in (6, 15, 25):
            try:
                cdp_ws_call(ws, "Page.navigate", {"url": url}, msg_id=900 + i, timeout=20)
            except Exception:
                pass
        time.sleep(3)
    assert before_val, "Baseline page never evaluated navigator.appName == 'Netscape'"
    print(f"[{time.time()-t0:.1f}s] BEFORE: {before_val}", flush=True)

    ps_before = ctl_json(["ps", "--session", sess])
    print("=== llvmvm-ctl ps (BEFORE) ===", flush=True)
    for pr in ps_before:
        print(f"  pid={pr['pid']} role={pr['role']} mods={pr['loaded_modules']} epoch={pr['epoch']} swaps={pr['swaps']}", flush=True)
    # Find the exact live renderer (or zygote-forked renderer) PID(s) that loaded mod_id.
    target_pids = []
    for pr in ps_before:
        if pr["role"] in ("renderer", "zygote"):
            r = subprocess.run([ctl, "inspect", str(pr["pid"]), "--session", sess, "--modules", "--json"],
                               text=True, capture_output=True)
            if r.returncode == 0 and mod_id in r.stdout:
                target_pids.append(pr["pid"])
    if not target_pids:
        # Fallback: pick the renderer/zygote with the most loaded modules.
        cands = [pr for pr in ps_before if pr["role"] in ("renderer", "zygote")]
        cands.sort(key=lambda x: x["loaded_modules"], reverse=True)
        assert cands, "No live renderer/zygote process found in llvmvm-ctl ps!"
        target_pids = [cands[0]["pid"]]
    print(f"Active tab renderer PID(s) with {mod_id}: {target_pids}", flush=True)
    rend_before = set(target_pids)
    # Capture screenshots cleanly via CDP; wait briefly for CSS repaint.
    time.sleep(1.0)
    save_shot(ws, os.path.join(shot_dir, "chrome-before-hotswap.png"), 100)

    # LIVE C++ HOTSWAP
    print(f"=== [3/5] Executing live C++ hotswap (--pid {target_pids}) ===", flush=True)
    t_swap = time.time()
    swap_results = []
    for pid in target_pids:
        res = subprocess.run([
            ctl, "swap", "--session", sess, "--pid", str(pid),
            "--module", mod_id, "--sub-module", "0", patched_o, "--json",
        ], text=True, capture_output=True)
        print(f"swap pid={pid} rc={res.returncode} stdout={res.stdout[:2000]}", flush=True)
        if res.stderr:
            print(f"swap pid={pid} stderr={res.stderr[:1000]}", flush=True)
        if res.returncode != 0:
            raise RuntimeError(f"llvmvm-ctl swap failed on pid={pid} rc={res.returncode}")
        swap_results.append(json.loads(res.stdout))
    print(f"swap took {(time.time()-t_swap)*1000:.1f} ms", flush=True)

    after_val = set_phase_badge(ws, "swapped", 101)
    print(f"[{time.time()-t0:.1f}s] AFTER:  {after_val}", flush=True)
    assert after_val["appName"] == "Chromium-on-LLVMVM", f"Expected hotswapped appName, got {after_val}"
    assert after_val["product"] == "LLVMVM-Hotswapped-v2", f"Expected hotswapped product, got {after_val}"
    assert after_val["codeName"] == "LLVMVM", f"Expected hotswapped codeName, got {after_val}"

    ps_after = ctl_json(["ps", "--session", sess])
    print("=== llvmvm-ctl ps (AFTER SWAP) ===", flush=True)
    for pr in ps_after:
        print(f"  pid={pr['pid']} role={pr['role']} mods={pr['loaded_modules']} epoch={pr['epoch']} swaps={pr['swaps']}", flush=True)
    live_after = {pr["pid"]: pr for pr in ps_after}
    assert rend_before.issubset(live_after.keys()), f"Renderer PIDs changed! {rend_before} vs {live_after.keys()}"
    assert any(live_after[pid]["swaps"] >= 1 and live_after[pid]["epoch"] >= 1 for pid in rend_before), \
        "Expected epoch>=1 and swaps>=1 on swapped renderer!"
    time.sleep(0.5)
    save_shot(ws, os.path.join(shot_dir, "chrome-after-hotswap.png"), 200)

    # O(1) ATOMIC ROLLBACK
    print(f"=== [4/5] Executing O(1) atomic rollback (--pid {target_pids}) ===", flush=True)
    t_rb = time.time()
    rb_results = []
    for pid in target_pids:
        rb_results.append(ctl_json(["rollback", "--session", sess, "--pid", str(pid), mod_id, "0"]))
    print(f"rollback took {(time.time()-t_rb)*1000:.1f} ms: {json.dumps(rb_results)[:1200]}", flush=True)

    rb_val = set_phase_badge(ws, "rollback", 103)
    print(f"[{time.time()-t0:.1f}s] ROLLBACK: {rb_val}", flush=True)
    assert rb_val["appName"] == "Netscape", f"Expected rolled-back appName, got {rb_val}"
    assert rb_val["product"] == "Gecko", f"Expected rolled-back product, got {rb_val}"

    ps_rb = ctl_json(["ps", "--session", sess])
    print("=== llvmvm-ctl ps (AFTER ROLLBACK) ===", flush=True)
    for pr in ps_rb:
        print(f"  pid={pr['pid']} role={pr['role']} mods={pr['loaded_modules']} epoch={pr['epoch']} swaps={pr['swaps']}", flush=True)
    live_rb = {pr["pid"]: pr for pr in ps_rb}
    assert rend_before.issubset(live_rb.keys()), f"Renderer PIDs changed after rollback! {rend_before} vs {live_rb.keys()}"
    time.sleep(0.5)
    save_shot(ws, os.path.join(shot_dir, "chrome-after-rollback.png"), 300)
    print("=== [5/5] SUCCESS: BEFORE -> HOTSWAP -> ROLLBACK all verified in the SAME live PIDs! ===", flush=True)
finally:
    try:
        os.killpg(p.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass
    errf.close()
PY

echo "=== Verifying chromium/src cleanliness ==="
git -C "$CHROMIUM_SRC" status --short
