#!/usr/bin/env python3
"""M4.1 Exit Gate: Real Chromium 147 base_unittests bitcode indexing + execution via llvmvm."""

from __future__ import annotations

import argparse
import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc

DEFAULT_GTEST_FILTER = (
    "StringUtilTest.TrimWhitespace:"
    "StringUtilTest.ToLowerASCII:"
    "CallbackTest.Types:"
    "CallbackTest.DefaultConstruction:"
    "JSONReaderTest.Whitespace:"
    "JSONReaderTest.InvalidString:"
    "RustLogIntegrationTest.CheckAllSeverity:"
    "RustLogIntegrationTest.Placeholders:"
    "SHA1Test.Test1:"
    "SHA1Test.Test2:"
    "ProtectedMemoryTest.*:"
    "ThreadLocalTest.*"
)


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify real Chromium 147 base_unittests on llvmvm")
    ap.add_argument("--build-dir", default=None)
    ap.add_argument("--out-dir", default=str(tc.CHROMIUM_OUT_LLVMVM))
    ap.add_argument("--manifest", default=None, help="Reuse existing base_unittests.llvmvm.manifest")
    ap.add_argument("--cache-dir", default=None, help="Persistent ObjectCache directory")
    ap.add_argument("--gtest-filter", default=DEFAULT_GTEST_FILTER)
    ap.add_argument("--timeout", type=float, default=300.0)
    args = ap.parse_args()

    bins = tc.locate_build_bins(args.build_dir)
    out_dir = Path(args.out_dir).resolve()
    if not (out_dir / "build.ninja").is_file():
        print(f"SKIP: Chromium out dir not found at {out_dir}")
        return 0

    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m4_base_unittests_"))
    try:
        manifest = Path(args.manifest) if args.manifest else (tmp / "base_unittests.llvmvm.manifest")
        if not manifest.is_file():
            t0 = time.monotonic()
            idx_res = tc.run_cmd(
                [
                    str(bins.llvmvm_index),
                    "--ninja-dir", str(out_dir),
                    "--target", "base_unittests",
                    "-o", str(manifest),
                ],
                timeout=120.0,
            )
            print(f"Indexed base_unittests in {time.monotonic() - t0:.2f}s")
            if idx_res.stdout.strip():
                print(idx_res.stdout.strip())

        cache_dir = Path(args.cache_dir) if args.cache_dir else (tmp / "objcache")
        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m4-base-unittests")
        # Run with virtual-exe pointing to out/LlvmVm/base_unittests so ICU/test data files resolve!
        cmd = [
            str(bins.llvmvm),
            "run",
            "--tier=1",
            f"--cache-dir={cache_dir}",
            f"--virtual-exe={out_dir / 'base_unittests'}",
            str(manifest),
            "--",
            f"--gtest_filter={args.gtest_filter}",
            "--single-process-tests",
        ]
        t1 = time.monotonic()
        res = tc.run_cmd(cmd, cwd=out_dir, env=env, timeout=args.timeout)
        elapsed = time.monotonic() - t1
        print(f"base_unittests completed in {elapsed:.2f}s")
        print(res.stdout)

        if "[  PASSED  ]" not in res.stdout or "[  FAILED  ]" in res.stdout:
            raise AssertionError(f"base_unittests did not cleanly pass:\n{res.stdout}\n{res.stderr}")

        print("PASS: m4_base_unittests (real Chromium 147 bitcode + libc++ + BoringSSL CREL + Rust + TLS)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
