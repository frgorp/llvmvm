#!/usr/bin/env python3
"""M1 Regression: On-disk .o and thin-archive member updates invalidate ObjectCache without re-indexing."""

from __future__ import annotations

import os
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def bump_mtime_future(path: Path, ref_path: Path) -> None:
    """Guarantees path.st_mtime_ns is strictly newer than ref_path.st_mtime_ns."""
    ref_ns = ref_path.stat().st_mtime_ns
    target_ns = max(time.time_ns(), ref_ns + 2_000_000_000)
    os.utime(path, ns=(target_ns, target_ns))


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_cache_inval_"))
    try:
        # 1. Direct .o + thin archive member .o + untouched .o
        tc.write_text(tmp / "direct.cc", 'extern "C" const char* direct_ver() { return "DIRECT_V1"; }\n')
        tc.write_text(tmp / "ar_mem.cc", 'extern "C" const char* ar_ver() { return "AR_V1"; }\n')
        tc.write_text(tmp / "steady.cc", 'extern "C" int steady_val() { return 42; }\n')
        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
extern "C" const char* direct_ver();
extern "C" const char* ar_ver();
extern "C" int steady_val();
int main() {
  std::printf("%s|%s|%d\n", direct_ver(), ar_ver(), steady_val());
  return 0;
}
""",
        )

        direct_o = tc.compile_cxx_bitcode(tmp / "direct.cc", tmp / "direct.o")
        ar_o = tc.compile_cxx_bitcode(tmp / "ar_mem.cc", tmp / "ar_mem.o")
        steady_o = tc.compile_cxx_bitcode(tmp / "steady.cc", tmp / "steady.o")
        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")
        thin_a = tc.make_thin_archive([ar_o], tmp / "libthin.a")

        manifest = tmp / "inval.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(direct_o), str(steady_o), str(thin_a),
            "-lstdc++",
        ])
        # Push manifest mtime slightly forward so initial objects satisfy st_mtime_ns < manifest_mtime_ns
        man_ns = manifest.stat().st_mtime_ns + 1_000_000_000
        os.utime(manifest, ns=(man_ns, man_ns))

        cache_dir = tmp / "objcache"

        # Run 1 (cold): populates ObjectCache
        _, _, env1 = tc.make_session_env(tmp, session_id="inval-1")
        r1 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env1,
        )
        assert r1.stdout.strip() == "DIRECT_V1|AR_V1|42", f"Unexpected run 1: {r1.stdout!r}"
        cached_v1 = {p: p.stat().st_mtime_ns for p in cache_dir.rglob("*.o")}
        assert len(cached_v1) >= 4, f"Expected >= 4 cached .o files, got {len(cached_v1)}"

        # Run 2 (warm): exact same output, zero new cache entries
        _, _, env2 = tc.make_session_env(tmp, session_id="inval-2")
        r2 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env2,
        )
        assert r2.stdout.strip() == "DIRECT_V1|AR_V1|42"
        assert set(cache_dir.rglob("*.o")) == set(cached_v1.keys()), "Warm hit created unexpected entries!"

        # Update direct.o IN PLACE without re-running llvmvm-index!
        tc.write_text(tmp / "direct.cc", 'extern "C" const char* direct_ver() { return "DIRECT_V2"; }\n')
        tc.compile_cxx_bitcode(tmp / "direct.cc", direct_o)
        bump_mtime_future(direct_o, manifest)

        _, _, env3 = tc.make_session_env(tmp, session_id="inval-3")
        r3 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env3,
        )
        assert r3.stdout.strip() == "DIRECT_V2|AR_V1|42", (
            f"Stale ObjectCache served old direct.o! Got: {r3.stdout!r}"
        )

        # Update thin-archive member ar_mem.o IN PLACE without rebuilding libthin.a or re-indexing!
        tc.write_text(tmp / "ar_mem.cc", 'extern "C" const char* ar_ver() { return "AR_V2"; }\n')
        tc.compile_cxx_bitcode(tmp / "ar_mem.cc", ar_o)
        bump_mtime_future(ar_o, manifest)

        _, _, env4 = tc.make_session_env(tmp, session_id="inval-4")
        r4 = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env4,
        )
        assert r4.stdout.strip() == "DIRECT_V2|AR_V2|42", (
            f"Stale ObjectCache served old thin-archive member ar_mem.o! Got: {r4.stdout!r}"
        )

        print("PASS: m1_objcache_invalidation (direct .o and thin-archive member updates invalidated without re-indexing)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
