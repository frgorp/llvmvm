#!/usr/bin/env python3
"""M1 Integration: llvmvm-index verification on real Chromium 147 out/LlvmVm base_unittests."""

from __future__ import annotations

import shutil
import struct
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def parse_manifest_header(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < 120:
        raise AssertionError(f"Manifest too small: {len(data)} bytes")
    magic = data[:8]
    if magic != b"LLVMVM01":
        raise AssertionError(f"Bad manifest magic: {magic!r}")
    # Unpack first fields matching ManifestHeader (#pragma pack(1)):
    # char magic[8], u32 version, u32 flags,
    # u64 str_off, u64 str_size,
    # u64 mods_off, u32 mod_count, u32 r0,
    # u64 sym_off, u32 sym_cap, u32 sym_count,
    # u64 ctors_off, u32 ctor_count, u32 r1,
    # u64 ext_libs_off, u32 ext_lib_count, u32 rpath_count, u64 rpaths_off
    (
        version,
        flags,
        str_off,
        str_size,
        mods_off,
        mod_count,
        _r0,
        sym_off,
        sym_cap,
        sym_count,
        ctors_off,
        ctor_count,
        _r1,
        ext_libs_off,
        ext_lib_count,
        rpath_count,
        rpaths_off,
    ) = struct.unpack_from("<IIQQQIIQIIQIIQIIQ", data, 8)
    return {
        "file_size": len(data),
        "version": version,
        "flags": flags,
        "module_count": mod_count,
        "sym_table_capacity": sym_cap,
        "sym_count": sym_count,
        "ctor_count": ctor_count,
        "ext_lib_count": ext_lib_count,
        "rpath_count": rpath_count,
    }


def main() -> int:
    bins = tc.locate_build_bins(
        tc.parse_build_dir_arg(sys.argv[1:]), need_vm=False, need_ctl=False
    )
    if not (tc.CHROMIUM_OUT_LLVMVM / "build.ninja").is_file():
        print(f"SKIP: Chromium out/LlvmVm not present at {tc.CHROMIUM_OUT_LLVMVM}")
        return 0

    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_idx_chrome_"))
    try:
        manifest = tmp / "base_unittests.llvmvm.manifest"
        t0 = time.monotonic()
        res = tc.run_cmd(
            [
                str(bins.llvmvm_index),
                "--ninja-dir", str(tc.CHROMIUM_OUT_LLVMVM),
                "--target", "base_unittests",
                "-o", str(manifest),
            ],
            timeout=120.0,
        )
        elapsed = time.monotonic() - t0
        print(f"llvmvm-index base_unittests completed in {elapsed:.2f}s")
        if res.stdout.strip():
            print(res.stdout.strip())

        hdr = parse_manifest_header(manifest)
        print(f"Manifest header: {hdr}")
        assert hdr["version"] == 1
        # Real Chromium base_unittests has ~3,446 bitcode + 123 boringssl native ELF + Rust .rlib modules
        assert hdr["module_count"] >= 1000, f"Expected >= 1000 modules, got {hdr['module_count']}"
        assert hdr["sym_count"] >= 20000, f"Expected >= 20000 symbols, got {hdr['sym_count']}"
        assert hdr["sym_table_capacity"] >= 2 * hdr["sym_count"]
        assert hdr["ctor_count"] >= 10, f"Expected >= 10 ctor entries, got {hdr['ctor_count']}"
        assert hdr["ext_lib_count"] >= 5, f"Expected external libs (glib/malloc_wrapper/etc), got {hdr['ext_lib_count']}"
        assert elapsed < 45.0, f"Parallel manifest indexing took too long: {elapsed:.2f}s"

        print("PASS: m1_index_chromium (real Chromium 147 base_unittests indexed cleanly)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
