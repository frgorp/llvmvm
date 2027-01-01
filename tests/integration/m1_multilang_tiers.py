#!/usr/bin/env python3
"""M1 Exit Gate: Multi-TU C++23 + Rust .rlib + Native SHT_CREL .S + Thin Archive across Tier 0, Tier 1, and Auto."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_multilang_"))
    try:
        # 1. C++23 virtual class hierarchy + split-LTO + whole-program-vtables
        tc.write_text(
            tmp / "shapes.h",
            """#pragma once
#include <cstdint>
struct Shape {
  virtual ~Shape() = default;
  virtual int64_t area() const = 0;
  virtual const char* kind() const = 0;
};
Shape* make_rect(int64_t w, int64_t h);
Shape* make_tri(int64_t b, int64_t h);
extern "C" int64_t cxx_callback_for_asm(int64_t x);
""",
        )

        tc.write_text(
            tmp / "shapes.cc",
            """#include "shapes.h"
#include <cstdio>

namespace {
struct Rect final : Shape {
  int64_t w_, h_;
  Rect(int64_t w, int64_t h) : w_(w), h_(h) {}
  int64_t area() const override { return w_ * h_; }
  const char* kind() const override { return "Rect"; }
};
struct Tri final : Shape {
  int64_t b_, h_;
  Tri(int64_t b, int64_t h) : b_(b), h_(h) {}
  int64_t area() const override { return (b_ * h_) / 2; }
  const char* kind() const override { return "Tri"; }
};
}  // namespace

Shape* make_rect(int64_t w, int64_t h) { return new Rect(w, h); }
Shape* make_tri(int64_t b, int64_t h) { return new Tri(b, h); }

extern "C" int64_t cxx_callback_for_asm(int64_t x) {
  return x * 3 + 7;
}
""",
        )

        # 2. Thin archive members: one used, one UNUSED with aborting ctor to verify reachability!
        tc.write_text(
            tmp / "ar_used.cc",
            """#include <cstdint>
static int64_t g_ar_init = 0;
__attribute__((constructor(150))) static void init_ar_used() {
  g_ar_init = 1234;
}
extern "C" int64_t thin_archive_compute(int64_t n) {
  return g_ar_init + n * n;
}
""",
        )
        tc.write_text(
            tmp / "ar_poison_unused.cc",
            """#include <cstdlib>
__attribute__((constructor(101))) static void poison_ctor() {
  std::abort();  // Must NEVER be pulled in from thin archive!
}
extern "C" int unused_poison_symbol() { return -1; }
""",
        )

        # 3. Rust 1.95 .rlib with LLVM 23 bitcode + lib.rmeta
        tc.write_text(
            tmp / "rust_math.rs",
            """#![no_std]
#[unsafe(no_mangle)]
pub extern "C" fn rust_mix(a: i64, b: i64) -> i64 {
    let mut acc: i64 = a.wrapping_mul(31).wrapping_add(b);
    for i in 1..=6i64 {
        acc = acc.wrapping_add(i.wrapping_mul(i));
    }
    acc
}
""",
        )

        # 4. Native x86_64 .S compiled with -Wa,--crel,--allow-experimental-crel
        # Uses BOTH RIP-relative .data load AND PLT call back into C++ bitcode!
        tc.write_text(
            tmp / "native_crel.S",
            """
.text
.globl asm_crel_transform
.type asm_crel_transform, @function
asm_crel_transform:
  pushq %rbx
  movq %rdi, %rbx
  call cxx_callback_for_asm@PLT
  addq asm_bias(%rip), %rax
  addq %rbx, %rax
  popq %rbx
  ret
.size asm_crel_transform, .-asm_crel_transform

.data
.align 8
asm_bias:
  .quad 500
""",
        )

        # 5. Main driver with hot loop to exercise --tier=auto tier-up!
        tc.write_text(
            tmp / "main.cc",
            """#include "shapes.h"
#include <cstdint>
#include <cstdio>
#include <memory>

extern "C" int64_t thin_archive_compute(int64_t n);
extern "C" int64_t rust_mix(int64_t a, int64_t b);
extern "C" int64_t asm_crel_transform(int64_t x);

__attribute__((noinline)) static int64_t hot_step(int64_t i) {
  return (i * 17) ^ (i + 3);
}

int main(int argc, char** argv) {
  std::unique_ptr<Shape> r(make_rect(12, 9));
  std::unique_ptr<Shape> t(make_tri(14, 10));

  int64_t rust_val = rust_mix(r->area(), t->area());
  int64_t asm_val = asm_crel_transform(11);
  int64_t ar_val = thin_archive_compute(9);

  int64_t hot_acc = 0;
  for (int64_t i = 0; i < 64; ++i) {
    hot_acc += hot_step(i);
  }

  std::printf("shapes=%s:%lld,%s:%lld rust=%lld asm=%lld ar=%lld hot=%lld argc=%d\\n",
              r->kind(), (long long)r->area(),
              t->kind(), (long long)t->area(),
              (long long)rust_val,
              (long long)asm_val,
              (long long)ar_val,
              (long long)hot_acc,
              argc);
  return 0;
}
""",
        )

        shapes_o = tc.compile_cxx_bitcode(tmp / "shapes.cc", tmp / "shapes.o")
        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")
        ar_used_o = tc.compile_cxx_bitcode(tmp / "ar_used.cc", tmp / "ar_used.o")
        ar_unused_o = tc.compile_cxx_bitcode(tmp / "ar_poison_unused.cc", tmp / "ar_poison_unused.o")
        thin_a = tc.make_thin_archive([ar_used_o, ar_unused_o], tmp / "libthin_test.a")
        rlib = tc.compile_rust_rlib(tmp / "rust_math.rs", "rust_math", tmp / "librust_math.rlib")
        asm_o = tc.compile_asm_crel(tmp / "native_crel.S", tmp / "native_crel.o")

        # Expected values:
        # Rect=108, Tri=70
        # rust_mix(108, 70) = 108*31 + 70 + (1+4+9+16+25+36) = 3348 + 70 + 91 = 3509
        # asm_crel_transform(11) = (11*3+7) + 500 + 11 = 40 + 500 + 11 = 551
        # thin_archive_compute(9) = 1234 + 81 = 1315
        # hot_acc = sum((i*17)^(i+3) for i in range(64))
        expected_hot = sum(((i * 17) ^ (i + 3)) for i in range(64))
        expected_line = (
            f"shapes=Rect:108,Tri:70 rust=3509 asm=551 ar=1315 hot={expected_hot} argc=3"
        )

        manifest = tmp / "multilang.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(shapes_o),
            str(asm_o),
            str(thin_a),
            str(rlib),
            "-lstdc++",
            "-lm",
        ])

        cache_dir = tmp / "objcache"
        outputs = {}
        for mode, extra in [
            ("tier0", ["--tier=0"]),
            ("tier1", ["--tier=1", f"--cache-dir={cache_dir}"]),
            ("auto", ["--tier=auto", "--tier0-threshold=5", f"--cache-dir={cache_dir}"]),
        ]:
            _, _, env = tc.make_session_env(tmp, session_id=f"m1-{mode}")
            res = tc.run_cmd(
                [str(bins.llvmvm), "run", *extra, str(manifest), "--", "arg1", "arg2"],
                env=env,
            )
            line = res.stdout.strip()
            outputs[mode] = line
            print(f"[{mode}] stdout: {line}")
            if line != expected_line:
                raise AssertionError(
                    f"{mode} output mismatch!\n  expected: {expected_line!r}\n  got:      {line!r}"
                )

        assert outputs["tier0"] == outputs["tier1"] == outputs["auto"] == expected_line
        print("PASS: m1_multilang_tiers (C++23 + Rust .rlib + SHT_CREL .S + thin .a identical across Tier 0/1/auto)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
