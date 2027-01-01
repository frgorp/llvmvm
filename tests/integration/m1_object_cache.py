#!/usr/bin/env python3
"""M1 Integration: Persistent disk ObjectCache warm-hit speed and .o + .meta sidecar verification."""

from __future__ import annotations

import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_objcache_"))
    try:
        objs = []
        # Generate 16 medium-sized C++23 TUs so cold CodeGen takes noticeable time vs warm cache hit
        decls = []
        calls = []
        for idx in range(16):
            src = tmp / f"tu_{idx}.cc"
            lines = [
                "#include <cstdint>",
                f"struct Calc{idx} {{",
                "  virtual ~Calc" + str(idx) + "() = default;",
                f"  virtual int64_t eval(int64_t x) const {{",
                "    int64_t acc = x;",
            ]
            for k in range(40):
                lines.append(f"    acc = (acc * {(idx + 3 + k) | 1}LL) ^ (acc >> 3) + {k * 13 + idx};")
            lines += [
                "    return acc;",
                "  }",
                "};",
                f'extern "C" int64_t run_tu_{idx}(int64_t x) {{ Calc{idx} c; return c.eval(x); }}',
            ]
            tc.write_text(src, "\n".join(lines) + "\n")
            objs.append(tc.compile_cxx_bitcode(src, tmp / f"tu_{idx}.o"))
            decls.append(f'extern "C" int64_t run_tu_{idx}(int64_t);')
            calls.append(f"  acc ^= run_tu_{idx}(acc + {idx + 1});")

        tc.write_text(
            tmp / "main.cc",
            "#include <cstdint>\n#include <cstdio>\n"
            + "\n".join(decls)
            + "\nint main() {\n  int64_t acc = 42;\n"
            + "\n".join(calls)
            + '\n  std::printf("cache_result=%lld\\n", (long long)acc);\n  return 0;\n}\n',
        )
        objs.append(tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o"))

        manifest = tmp / "cache_test.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            *[str(o) for o in objs],
            "-lstdc++",
        ])

        cache_dir = tmp / "disk_cache"
        _, _, env1 = tc.make_session_env(tmp, session_id="m1-cache-cold")
        t0 = time.monotonic()
        r_cold = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env1,
        )
        t_cold = time.monotonic() - t0

        o_files = sorted(cache_dir.rglob("*.o"))
        meta_files = sorted(cache_dir.rglob("*.meta"))
        print(f"Cold run: {t_cold*1000:.1f}ms | cached .o={len(o_files)} .meta={len(meta_files)} | out={r_cold.stdout.strip()}")
        assert len(o_files) >= 17, f"Expected >= 17 cached .o files, got {len(o_files)}"
        assert len(meta_files) == len(o_files), (
            f"Expected 1:1 .meta sidecar for every .o ({len(meta_files)} vs {len(o_files)})"
        )
        for of in o_files:
            assert of.read_bytes()[:4] == b"\x7fELF", f"Cached {of} is not an ELF object"
        for mf in meta_files:
            assert mf.stat().st_size > 0, f"Empty .meta sidecar: {mf}"

        # Record mtimes to verify warm run does NOT overwrite cached entries
        mtimes_before = {p: p.stat().st_mtime_ns for p in o_files}

        _, _, env2 = tc.make_session_env(tmp, session_id="m1-cache-warm")
        t1 = time.monotonic()
        r_warm = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", f"--cache-dir={cache_dir}", str(manifest)],
            env=env2,
        )
        t_warm = time.monotonic() - t1
        print(f"Warm run: {t_warm*1000:.1f}ms | out={r_warm.stdout.strip()}")

        assert r_cold.stdout == r_warm.stdout, "Cold and warm outputs differ!"
        assert len(list(cache_dir.rglob("*.o"))) == len(o_files), "Warm run created unexpected new cache entries!"
        for p, mt in mtimes_before.items():
            assert p.stat().st_mtime_ns == mt, f"Warm run rewrote cached object {p}"

        print(f"PASS: m1_object_cache (cold={t_cold*1000:.1f}ms, warm={t_warm*1000:.1f}ms, {len(o_files)} .o+.meta verified)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
