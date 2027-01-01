#!/usr/bin/env python3
"""M1 Integration: Tier 0 IRInterpreter stress test compiled via Chromium Clang 23 bitcode vs Tier 1."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_interp_stress_"))
    try:
        tc.write_text(
            tmp / "interp_stress.cc",
            r"""
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

struct Big4 {
  int64_t a, b, c, d;
};

__attribute__((noinline)) Big4 make_big4(int64_t seed) {
  return {seed, seed * 2 + 1, seed * 3 + 2, seed * 4 + 3};
}

__attribute__((noinline)) int64_t sum_big4(Big4 v) {
  return v.a + v.b + v.c + v.d;
}

extern "C" int cmp_ints(const void* lhs, const void* rhs) {
  int a = *static_cast<const int*>(lhs);
  int b = *static_cast<const int*>(rhs);
  return (a > b) - (a < b);
}

__attribute__((noinline)) int64_t sum_varargs(int count, ...) {
  va_list ap;
  va_start(ap, count);
  int64_t total = 0;
  for (int i = 0; i < count; ++i) {
    if (i % 2 == 0) {
      total += va_arg(ap, int);
    } else {
      total += static_cast<int64_t>(va_arg(ap, double) * 10.0);
    }
  }
  va_end(ap);
  return total;
}

typedef int32_t v4i32 __attribute__((vector_size(16)));

__attribute__((noinline)) int64_t simd_and_intrinsics(int32_t base) {
  v4i32 a = {base, base + 1, base + 2, base + 3};
  v4i32 b = {10, 20, 30, 40};
  v4i32 c = a * b + a;
  int64_t vsum = c[0] + c[1] + c[2] + c[3];

  uint64_t bits = 0x0102030405060708ULL;
  uint64_t sw = __builtin_bswap64(bits);
  int pop = __builtin_popcountll(sw);
  int clz = __builtin_clz(0x00100000u);

  int32_t ov_res = 0;
  bool ov = __builtin_add_overflow(2147483640, 100, &ov_res);

  unsigned __int128 big = (static_cast<unsigned __int128>(1ULL << 50) *
                           static_cast<unsigned __int128>(1ULL << 30));
  uint64_t hi = static_cast<uint64_t>(big >> 64);

  return vsum + pop + clz + (ov ? 1 : 0) + static_cast<int64_t>(hi);
}

__attribute__((noinline)) int64_t test_atomics() {
  std::atomic<int64_t> x{100};
  int64_t prev = x.fetch_add(25, std::memory_order_seq_cst);
  int64_t expected = 125;
  bool ok = x.compare_exchange_strong(expected, 500);
  int64_t old_xor = x.fetch_xor(0xFF);
  return prev + (ok ? 1 : 0) + old_xor + x.load();
}

int main() {
  int arr[8] = {99, -12, 7, 42, 0, 13, -100, 5};
  std::qsort(arr, 8, sizeof(int), cmp_ints);

  Big4 b = make_big4(11);
  int64_t bsum = sum_big4(b);
  int64_t vsum = sum_varargs(4, 10, 2.5, 30, 4.5);
  int64_t ssum = simd_and_intrinsics(5);
  int64_t asum = test_atomics();

  std::printf("sorted=%d,%d,%d,%d,%d,%d,%d,%d big=%lld va=%lld simd=%lld atom=%lld\n",
              arr[0], arr[1], arr[2], arr[3], arr[4], arr[5], arr[6], arr[7],
              (long long)bsum, (long long)vsum, (long long)ssum, (long long)asum);
  return 0;
}
""",
        )

        # Compile at -O1 so Clang preserves real varargs, atomics, SIMD, sret/byval IR
        obj = tc.compile_cxx_bitcode(
            tmp / "interp_stress.cc",
            tmp / "interp_stress.o",
            opt_level="-O1",
        )
        manifest = tmp / "interp_stress.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(obj),
            "-lstdc++",
            "-lm",
        ])

        results = {}
        for mode, flags in [
            ("tier0", ["--tier=0"]),
            ("tier1", ["--tier=1", "--no-cache"]),
            ("auto", ["--tier=auto", "--tier0-threshold=2", "--no-cache"]),
        ]:
            _, _, env = tc.make_session_env(tmp, session_id=f"m1-interp-{mode}")
            r = tc.run_cmd([str(bins.llvmvm), "run", *flags, str(manifest)], env=env)
            results[mode] = r.stdout.strip()
            print(f"[{mode}] {results[mode]}")

        if not (results["tier0"] == results["tier1"] == results["auto"]):
            raise AssertionError(f"Tier divergence detected: {results}")
        if "sorted=-100,-12,0,5,7,13,42,99" not in results["tier0"]:
            raise AssertionError(f"qsort callback failed: {results['tier0']}")
        print("PASS: m1_interp_stress (all Tier 0 stress scenarios match Tier 1 & auto)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
