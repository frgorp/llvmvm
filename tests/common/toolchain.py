#!/usr/bin/env python3
"""Shared toolchain, compilation, control-plane, and PNG verification helpers for llvmvm tests."""

from __future__ import annotations

import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parents[2]
_HOME = Path.home()
CHROMIUM_SRC = Path(
    os.environ.get("CHROMIUM_SRC", str(_HOME / "workspace/chromium/src"))
)
CHROMIUM_LLVM_BIN = CHROMIUM_SRC / "third_party/llvm-build/Release+Asserts/bin"
CHROMIUM_RUST_BIN = CHROMIUM_SRC / "third_party/rust-toolchain/bin"
CHROMIUM_OUT_LLVMVM = Path(
    os.environ.get("CHROMIUM_OUT_DIR", str(CHROMIUM_SRC / "out/LlvmVm"))
)
CHROMIUM_RUST_SYSROOT = CHROMIUM_OUT_LLVMVM / "local_rustc_sysroot"
LLVM23_INSTALL_BIN = Path(
    os.environ.get(
        "LLVMVM_LLVM_BIN", str(_HOME / ".cache/llvmvm/llvm-23-install/bin")
    )
)


def _detect_gcc_install_dir() -> str:
    env_val = os.environ.get("LLVMVM_GCC_INSTALL_DIR")
    if env_val is not None:
        return env_val
    gcc_root = Path("/usr/lib/gcc/x86_64-linux-gnu")
    cxx_root = Path("/usr/include/c++")
    if gcc_root.is_dir() and cxx_root.is_dir():
        versions = []
        for entry in gcc_root.iterdir():
            if entry.is_dir() and (cxx_root / entry.name / "vector").is_file():
                try:
                    versions.append((int(entry.name.split(".")[0]), entry))
                except ValueError:
                    pass
        if versions:
            versions.sort(key=lambda pair: pair[0], reverse=True)
            return str(versions[0][1])
    return ""


def _pick_tool(env_var: str, preferred: Path, fallback_name: str) -> str:
    val = os.environ.get(env_var)
    if val:
        return val
    if preferred.is_file():
        return str(preferred)
    return shutil.which(fallback_name) or str(preferred)


GCC_INSTALL_DIR = _detect_gcc_install_dir()
_GCC_FLAGS: List[str] = (
    [f"--gcc-install-dir={GCC_INSTALL_DIR}"] if GCC_INSTALL_DIR else []
)

CLANG = _pick_tool("LLVMVM_CLANG", CHROMIUM_LLVM_BIN / "clang", "clang")
CLANGXX = _pick_tool("LLVMVM_CLANGXX", CHROMIUM_LLVM_BIN / "clang++", "clang++")
LLVM_AR = _pick_tool("LLVMVM_LLVM_AR", CHROMIUM_LLVM_BIN / "llvm-ar", "llvm-ar")
LLVM_NM = _pick_tool("LLVMVM_LLVM_NM", CHROMIUM_LLVM_BIN / "llvm-nm", "llvm-nm")
RUSTC = _pick_tool("LLVMVM_RUSTC", CHROMIUM_RUST_BIN / "rustc", "rustc")
LLVM_AS = _pick_tool("LLVMVM_LLVM_AS", LLVM23_INSTALL_BIN / "llvm-as", "llvm-as")
LLVM_DIS = _pick_tool("LLVMVM_LLVM_DIS", LLVM23_INSTALL_BIN / "llvm-dis", "llvm-dis")
LLVM_BCANALYZER = _pick_tool(
    "LLVMVM_LLVM_BCANALYZER",
    LLVM23_INSTALL_BIN / "llvm-bcanalyzer",
    "llvm-bcanalyzer",
)

CHROMIUM_LTO_FLAGS = [
    "-fPIC",
    "-O2",
    "-flto=thin",
    "-fsplit-lto-unit",
    "-fwhole-program-vtables",
    "-Wa,--crel,--allow-experimental-crel",
    "-g",
]


@dataclass
class BuildBins:
    build_dir: Path
    llvmvm: Path
    llvmvm_index: Path
    llvmvm_ctl: Path


def locate_build_bins(
    build_dir: Optional[str] = None,
    *,
    need_vm: bool = True,
    need_index: bool = True,
    need_ctl: bool = True,
) -> BuildBins:
    raw = build_dir or os.environ.get("LLVMVM_BUILD_DIR") or str(REPO_ROOT / "build-verify")
    bd = Path(raw).resolve()
    # Support CMake placing tools in build_dir/src/tools or build_dir/bin or build_dir/
    candidates = [bd / "src/tools", bd / "bin", bd]

    def find_bin(name: str, required: bool) -> Path:
        for c in candidates:
            p = c / name
            if p.is_file() and os.access(p, os.X_OK):
                return p
        if not required:
            return bd / "src/tools" / name
        raise FileNotFoundError(
            f"Could not find executable '{name}' under {bd} (checked {candidates})"
        )

    return BuildBins(
        build_dir=bd,
        llvmvm=find_bin("llvmvm", need_vm),
        llvmvm_index=find_bin("llvmvm-index", need_index),
        llvmvm_ctl=find_bin("llvmvm-ctl", need_ctl),
    )


def run_cmd(
    cmd: Sequence[str],
    *,
    cwd: Optional[Path] = None,
    env: Optional[Dict[str, str]] = None,
    timeout: float = 120.0,
    check: bool = True,
) -> subprocess.CompletedProcess:
    merged_env = os.environ.copy()
    if env:
        merged_env.update(env)
    proc = subprocess.run(
        [str(x) for x in cmd],
        cwd=str(cwd) if cwd else None,
        env=merged_env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )
    if check and proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (rc={proc.returncode}): {' '.join(map(str, cmd))}\n"
            f"--- STDOUT ---\n{proc.stdout}\n"
            f"--- STDERR ---\n{proc.stderr}\n"
        )
    return proc


def write_text(path: Path, content: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def compile_cxx_bitcode(
    src: Path,
    out: Path,
    *,
    extra_flags: Sequence[str] = (),
    chromium_flags: bool = True,
    exceptions: bool = False,
    rtti: bool = False,
    opt_level: str = "-O2",
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        CLANGXX,
        *_GCC_FLAGS,
        "-std=c++23",
        "-fPIC",
        opt_level,
        "-g",
    ]
    if chromium_flags:
        cmd.extend([
            "-flto=thin",
            "-fsplit-lto-unit",
            "-fwhole-program-vtables",
            "-Wa,--crel,--allow-experimental-crel",
        ])
    else:
        cmd.append("-emit-llvm")
    if not exceptions:
        cmd.append("-fno-exceptions")
    else:
        cmd.append("-fexceptions")
    if not rtti:
        cmd.append("-fno-rtti")
    else:
        cmd.append("-frtti")
    cmd.extend(extra_flags)
    cmd.extend(["-c", str(src), "-o", str(out)])
    run_cmd(cmd)
    return out


def compile_c_bitcode(
    src: Path,
    out: Path,
    *,
    extra_flags: Sequence[str] = (),
    chromium_flags: bool = True,
    opt_level: str = "-O2",
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        CLANG,
        *_GCC_FLAGS,
        "-fPIC",
        opt_level,
        "-g",
    ]
    if chromium_flags:
        cmd.extend([
            "-flto=thin",
            "-fsplit-lto-unit",
            "-Wa,--crel,--allow-experimental-crel",
        ])
    else:
        cmd.append("-emit-llvm")
    cmd.extend(extra_flags)
    cmd.extend(["-c", str(src), "-o", str(out)])
    run_cmd(cmd)
    return out


def compile_asm_crel(
    src: Path,
    out: Path,
    *,
    use_crel: bool = True,
    extra_flags: Sequence[str] = (),
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [CLANG, *_GCC_FLAGS, "-fPIC"]
    if use_crel:
        cmd.append("-Wa,--crel,--allow-experimental-crel")
    cmd.extend(extra_flags)
    cmd.extend(["-c", str(src), "-o", str(out)])
    run_cmd(cmd)
    if use_crel:
        # Verify SHT_CREL was actually emitted when relocations exist
        sec = run_cmd(["readelf", "-S", str(out)], check=False).stdout
        if ".crel." not in sec and ".rela." in sec:
            raise RuntimeError(f"Expected SHT_CREL in {out}, got RELA:\n{sec}")
    return out


def compile_rust_rlib(
    src: Path,
    crate_name: str,
    out: Path,
    *,
    extra_flags: Sequence[str] = (),
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        RUSTC,
        "--crate-type=rlib",
        f"--crate-name={crate_name}",
        "-C", "relocation-model=pic",
        "-Z", "split-lto-unit",
        "-C", "linker-plugin-lto=yes",
        "-C", "panic=abort",
        "-C", "opt-level=2",
    ]
    if CHROMIUM_RUST_SYSROOT.is_dir():
        cmd.extend(["--sysroot", str(CHROMIUM_RUST_SYSROOT)])
    cmd.extend(extra_flags)
    cmd.extend(["-o", str(out), str(src)])
    run_cmd(cmd)
    # Sanity check: lib.rmeta must be present inside the .rlib so we genuinely test skipping it
    members = run_cmd([LLVM_AR, "t", str(out)]).stdout.splitlines()
    if "lib.rmeta" not in members:
        raise RuntimeError(f"Expected lib.rmeta in {out}, found members: {members}")
    return out


def compile_shared_lib(
    src: Path,
    out: Path,
    *,
    cpp: bool = True,
    exceptions: bool = True,
    extra_flags: Sequence[str] = (),
) -> Path:
    out.parent.mkdir(parents=True, exist_ok=True)
    compiler = CLANGXX if cpp else CLANG
    cmd = [
        compiler,
        *_GCC_FLAGS,
        "-shared",
        "-fPIC",
        "-O2",
        "-g",
    ]
    if cpp:
        cmd.append("-std=c++23")
        cmd.append("-fexceptions" if exceptions else "-fno-exceptions")
        cmd.append("-frtti" if exceptions else "-fno-rtti")
    cmd.extend(extra_flags)
    cmd.extend([str(src), "-o", str(out)])
    run_cmd(cmd)
    return out


def make_thin_archive(objs: Sequence[Path], out: Path) -> Path:
    """Builds a GNU thin archive WITHOUT a symbol table (exact Chromium `llvm-ar -T -S`)."""
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists():
        out.unlink()
    # Use relative paths from archive directory just like Chromium!
    rel_objs = [os.path.relpath(str(o), str(out.parent)) for o in objs]
    run_cmd([LLVM_AR, "-T", "-S", "-r", "-c", "-D", str(out.name), *rel_objs], cwd=out.parent)
    magic = out.read_bytes()[:8]
    if magic != b"!<thin>\n":
        raise RuntimeError(f"Expected GNU thin archive magic in {out}, got {magic!r}")
    return out


def make_session_env(base_dir: Path, session_id: Optional[str] = None) -> Tuple[str, Path, Dict[str, str]]:
    sid = session_id or f"test-{uuid.uuid4().hex[:10]}"
    ctrl_dir = base_dir / "ctrl"
    ctrl_dir.mkdir(parents=True, exist_ok=True)
    env = {
        "LLVMVM_SESSION": sid,
        "XDG_RUNTIME_DIR": str(ctrl_dir),
    }
    return sid, ctrl_dir, env


def find_session_procs(ctrl_dir: Path, session_id: str) -> List[Dict[str, Any]]:
    sess_dir = ctrl_dir / "llvmvm" / session_id
    if not sess_dir.is_dir():
        return []
    out = []
    for p in sorted(sess_dir.glob("proc-*.json")):
        try:
            data = json.loads(p.read_text(encoding="utf-8"))
            data["_desc_path"] = str(p)
            out.append(data)
        except Exception:
            pass
    return out


def wait_for_procs(
    ctrl_dir: Path,
    session_id: str,
    *,
    min_count: int = 1,
    expected_roles: Optional[Iterable[str]] = None,
    timeout: float = 20.0,
) -> List[Dict[str, Any]]:
    deadline = time.monotonic() + timeout
    want_roles = set(expected_roles) if expected_roles else None
    last: List[Dict[str, Any]] = []
    while time.monotonic() < deadline:
        procs = find_session_procs(ctrl_dir, session_id)
        # Only count procs whose socket actually exists
        live = [p for p in procs if p.get("socket_path") and Path(p["socket_path"]).exists()]
        last = live
        if len(live) >= min_count:
            if not want_roles or want_roles.issubset({p.get("role") for p in live}):
                return live
        time.sleep(0.05)
    raise TimeoutError(
        f"Timed out waiting for >= {min_count} procs (roles={want_roles}) in session "
        f"{session_id} under {ctrl_dir}; saw: {last}"
    )


def send_jsonrpc(socket_path: str, method: str, params: Optional[Dict[str, Any]] = None, timeout: float = 15.0) -> Dict[str, Any]:
    req = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}
    payload = (json.dumps(req) + "\n").encode("utf-8")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(socket_path)
        s.sendall(payload)
        chunks = []
        while True:
            b = s.recv(65536)
            if not b:
                break
            chunks.append(b)
            if b"\n" in b:
                break
    raw = b"".join(chunks).decode("utf-8").strip()
    return json.loads(raw)


def parse_json_from_output(text: str) -> Optional[Any]:
    text = text.strip()
    if not text:
        return None
    try:
        return json.loads(text)
    except json.JSONDecodeError:
        pass
    # Try locating outermost JSON object or array
    for open_ch, close_ch in (("{", "}"), ("[", "]")):
        i = text.find(open_ch)
        j = text.rfind(close_ch)
        if i != -1 and j > i:
            try:
                return json.loads(text[i : j + 1])
            except json.JSONDecodeError:
                pass
    return None


def decode_png_rgb_stats(png_path: Path) -> Dict[str, Any]:
    """Pure-Python PNG decoder verifying valid PNG, dimensions, and non-blank pixel entropy."""
    data = png_path.read_bytes()
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{png_path} is not a valid PNG file")

    pos = 8
    width = height = bit_depth = color_type = 0
    idat_chunks: List[bytes] = []
    while pos + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[pos : pos + 8])
        pos += 8
        chunk = data[pos : pos + length]
        pos += length + 4  # skip CRC
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(
                ">IIBBBBB", chunk
            )
            if bit_depth != 8 or interlace != 0:
                raise ValueError(f"Unsupported PNG format: depth={bit_depth} interlace={interlace}")
        elif ctype == b"IDAT":
            idat_chunks.append(chunk)
        elif ctype == b"IEND":
            break

    if width == 0 or height == 0 or not idat_chunks:
        raise ValueError(f"PNG missing IHDR or IDAT: {png_path}")

    bpp_map = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}
    bpp = bpp_map.get(color_type)
    if bpp is None:
        raise ValueError(f"Unsupported PNG color_type={color_type}")

    raw = zlib.decompress(b"".join(idat_chunks))
    stride = width * bpp
    expected_len = height * (1 + stride)
    if len(raw) < expected_len:
        raise ValueError(f"Truncated PNG IDAT: got {len(raw)}, expected {expected_len}")

    # Reconstruct unfiltered scanlines (standard PNG filters 0..4)
    prev = bytearray(stride)
    pixels = bytearray()
    offset = 0
    for _ in range(height):
        ftype = raw[offset]
        offset += 1
        row = bytearray(raw[offset : offset + stride])
        offset += stride
        if ftype == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                row[i] = (row[i] + ((a + b) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                row[i] = (row[i] + pr) & 0xFF
        pixels.extend(row)
        prev = row

    # Sample pixels across grid to check non-blank / color diversity
    unique_colors = set()
    non_white = 0
    non_black = 0
    step_x = max(1, width // 64)
    step_y = max(1, height // 64)
    sampled = 0
    for y in range(0, height, step_y):
        row_off = y * stride
        for x in range(0, width, step_x):
            px = tuple(pixels[row_off + x * bpp : row_off + (x + 1) * bpp])
            unique_colors.add(px)
            sampled += 1
            rgb = px[:3] if bpp >= 3 else (px[0], px[0], px[0])
            if rgb != (255, 255, 255):
                non_white += 1
            if rgb != (0, 0, 0):
                non_black += 1

    return {
        "width": width,
        "height": height,
        "color_type": color_type,
        "bpp": bpp,
        "sampled_pixels": sampled,
        "unique_colors": len(unique_colors),
        "non_white_pixels": non_white,
        "non_black_pixels": non_black,
        "sha256_pixels": zlib.crc32(pixels) & 0xFFFFFFFF,
        "raw_pixels": bytes(pixels),
    }


def parse_build_dir_arg(argv: Sequence[str]) -> Optional[str]:
    for i, arg in enumerate(argv):
        if arg == "--build-dir" and i + 1 < len(argv):
            return argv[i + 1]
        if arg.startswith("--build-dir="):
            return arg.split("=", 1)[1]
    return None
