#!/usr/bin/env python3
"""M1 Regression: `llvmvm-index --incremental`, `--no-cache`, and `--scan-cache`."""

from __future__ import annotations

import os
import re
import shutil
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def ensure_newer_present(path: Path, ref_ns: int) -> None:
    """Ensures `path` mtime is strictly newer than `ref_ns` without setting a future timestamp."""
    while path.stat().st_mtime_ns <= ref_ns:
        time.sleep(0.01)
        os.utime(path, None)


def parse_cache_stats(stdout: str) -> tuple[int, int] | None:
    m_hits = re.search(r"^\s*cache_hits:\s*(\d+)\s*$", stdout, re.M)
    m_miss = re.search(r"^\s*cache_misses:\s*(\d+)\s*$", stdout, re.M)
    if not m_hits and not m_miss:
        return None
    assert m_hits and m_miss, f"partial cache stats in stdout:\n{stdout}"
    return int(m_hits.group(1)), int(m_miss.group(1))


def run_index(
    bins: tc.BuildBins,
    work_dir: Path,
    manifest: Path,
    inputs: list[str],
    extra_flags: list[str] | None = None,
) -> str:
    cmd = [
        str(bins.llvmvm_index),
        "-o", str(manifest),
        "--base-dir", str(work_dir),
        *(extra_flags or []),
        *inputs,
        "-lstdc++",
    ]
    return tc.run_cmd(cmd, cwd=work_dir).stdout


def assert_identical_manifest(got: Path, ref: Path, label: str) -> None:
    b_got = got.read_bytes()
    b_ref = ref.read_bytes()
    assert b_got == b_ref, (
        f"[{label}] incremental manifest differs from --no-cache baseline "
        f"(got {len(b_got)} bytes, ref {len(b_ref)} bytes)"
    )


def assert_no_stray_cache_temps(directory: Path, label: str) -> None:
    strays = [
        p.name for p in directory.iterdir()
        if ".scancache" in p.name and not p.name.endswith(".scancache")
    ]
    assert not strays, f"[{label}] leftover temporary scancache file(s): {strays}"


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_vm=False, need_ctl=False)
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_index_inc_"))
    try:
        # 1. Direct split-LTO C++23 objects
        tc.write_text(
            tmp / "main.cc",
            r"""extern "C" int direct_fn();
extern "C" int thin_a_fn();
extern "C" int reg_a_fn();
extern "C" int asm_id(int x);
struct Base { virtual ~Base() = default; virtual int k() const { return 1; } };
struct Impl : Base { int k() const override { return 2; } };
int main() {
  Impl x;
  return x.k() + direct_fn() + thin_a_fn() + reg_a_fn() + asm_id(5);
}
""",
        )
        tc.write_text(tmp / "direct.cc", 'extern "C" int direct_fn() { return 10; }\n')
        tc.write_text(tmp / "extra.cc", 'extern "C" int extra_fn() { return 99; }\n')

        # 2. Thin archive members (one reachable & later edited, one reachable & untouched, one unused)
        tc.write_text(
            tmp / "thin_a.cc",
            'extern "C" int thin_b_fn();\nextern "C" int thin_a_fn() { return 20 + thin_b_fn(); }\n',
        )
        tc.write_text(tmp / "thin_b.cc", 'extern "C" int thin_b_fn() { return 3; }\n')
        tc.write_text(tmp / "thin_unused.cc", 'extern "C" int thin_unused_fn() { return 777; }\n')

        # 3. Regular archive members (one reachable & later edited, one reachable & untouched)
        tc.write_text(
            tmp / "reg_a.cc",
            'extern "C" int reg_b_fn();\nextern "C" int reg_a_fn() { return 30 + reg_b_fn(); }\n',
        )
        tc.write_text(tmp / "reg_b.cc", 'extern "C" int reg_b_fn() { return 4; }\n')

        # 4. Native ELF assembly object (SHT_CREL)
        tc.write_text(
            tmp / "native.S",
            r""".text
.globl asm_id
.type asm_id, @function
asm_id:
  movl %edi, %eax
  ret
.size asm_id, .-asm_id
""",
        )

        for name in ("main", "direct", "extra", "thin_a", "thin_b", "thin_unused", "reg_a", "reg_b"):
            tc.compile_cxx_bitcode(tmp / f"{name}.cc", tmp / f"{name}.o")
        tc.compile_asm_crel(tmp / "native.S", tmp / "native.o")

        tc.make_thin_archive(
            [tmp / "thin_a.o", tmp / "thin_b.o", tmp / "thin_unused.o"],
            tmp / "libthin.a",
        )

        def rebuild_reg_archive() -> None:
            ar = tmp / "libreg.a"
            if ar.exists():
                ar.unlink()
            tc.run_cmd([tc.LLVM_AR, "-r", "-c", "-D", str(ar), "reg_a.o", "reg_b.o"], cwd=tmp)

        rebuild_reg_archive()

        inputs = ["main.o", "direct.o", "extra.o", "native.o", "libthin.a", "libreg.a"]
        ref_manifest = tmp / "ref.llvmvm.manifest"
        inc_manifest = tmp / "inc.llvmvm.manifest"
        scancache = Path(str(inc_manifest) + ".scancache")

        # Baseline (--no-cache)
        out_ref = run_index(bins, tmp, ref_manifest, inputs, ["--no-cache"])
        assert parse_cache_stats(out_ref) is None, f"unexpected cache stats on --no-cache:\n{out_ref}"
        assert not Path(str(ref_manifest) + ".scancache").exists()

        # 1. Cold --incremental
        out_cold = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        stats_cold = parse_cache_stats(out_cold)
        assert stats_cold is not None and stats_cold[0] == 0 and stats_cold[1] > 0, stats_cold
        assert scancache.is_file() and scancache.read_bytes()[:8] == b"LLVMSC01"
        assert_identical_manifest(inc_manifest, ref_manifest, "cold")
        assert_no_stray_cache_temps(tmp, "cold")
        print(f"1. Cold --incremental OK (hits={stats_cold[0]}, misses={stats_cold[1]})")

        # 2. Warm no-op --incremental (0 misses; scancache must NOT be rewritten)
        sc_stat_before = scancache.stat()
        out_warm = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        stats_warm = parse_cache_stats(out_warm)
        assert stats_warm is not None and stats_warm[0] > 0 and stats_warm[1] == 0, stats_warm
        sc_stat_after = scancache.stat()
        assert sc_stat_after.st_ino == sc_stat_before.st_ino
        assert sc_stat_after.st_mtime_ns == sc_stat_before.st_mtime_ns
        assert_identical_manifest(inc_manifest, ref_manifest, "warm")
        print(f"2. Warm no-op --incremental OK (hits={stats_warm[0]}, misses=0, cache not rewritten)")

        # 3. Custom --scan-cache path (does not touch default scancache)
        custom_manifest = tmp / "custom.llvmvm.manifest"
        custom_cache = tmp / "alt_cache" / "my.scancache"
        custom_cache.parent.mkdir()
        out_cc1 = run_index(bins, tmp, custom_manifest, inputs, ["--incremental", "--scan-cache", str(custom_cache)])
        st_cc1 = parse_cache_stats(out_cc1)
        assert st_cc1 is not None and st_cc1[0] == 0 and st_cc1[1] > 0, st_cc1
        assert custom_cache.is_file() and not Path(str(custom_manifest) + ".scancache").exists()
        out_cc2 = run_index(bins, tmp, custom_manifest, inputs, ["--incremental", "--scan-cache", str(custom_cache)])
        st_cc2 = parse_cache_stats(out_cc2)
        assert st_cc2 is not None and st_cc2[0] > 0 and st_cc2[1] == 0, st_cc2
        assert_identical_manifest(custom_manifest, ref_manifest, "custom-scan-cache")
        print(f"3. Custom --scan-cache OK (cold misses={st_cc1[1]}, warm hits={st_cc2[0]})")

        # 4. Edit direct .o (add symbol + change return value) -> only 1 miss, byte-identical to fresh full
        mt_dir = (tmp / "direct.o").stat().st_mtime_ns
        tc.write_text(
            tmp / "direct.cc",
            'extern "C" int direct_fn() { return 111; }\nextern "C" int direct_added() { return 7; }\n',
        )
        tc.compile_cxx_bitcode(tmp / "direct.cc", tmp / "direct.o")
        ensure_newer_present(tmp / "direct.o", mt_dir)
        run_index(bins, tmp, ref_manifest, inputs, ["--no-cache"])
        out_dir = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_dir = parse_cache_stats(out_dir)
        assert st_dir is not None and st_dir[1] == 1 and st_dir[0] > 0, st_dir
        assert_identical_manifest(inc_manifest, ref_manifest, "direct-edit")
        print(f"4. Direct .o edit OK (hits={st_dir[0]}, misses={st_dir[1]})")

        # 5. Edit thin-archive member .o only (thin_b.o untouched) -> only 1 miss
        mt_ta = (tmp / "thin_a.o").stat().st_mtime_ns
        tc.write_text(
            tmp / "thin_a.cc",
            'extern "C" int thin_b_fn();\n'
            'extern "C" int thin_a_fn() { return 222 + thin_b_fn(); }\n'
            'extern "C" int thin_a_extra() { return 9; }\n',
        )
        tc.compile_cxx_bitcode(tmp / "thin_a.cc", tmp / "thin_a.o")
        ensure_newer_present(tmp / "thin_a.o", mt_ta)
        run_index(bins, tmp, ref_manifest, inputs, ["--no-cache"])
        out_ta = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_ta = parse_cache_stats(out_ta)
        assert st_ta is not None and st_ta[1] == 1 and st_ta[0] > 0, st_ta
        assert_identical_manifest(inc_manifest, ref_manifest, "thin-member-edit")
        print(f"5. Thin archive member edit OK (hits={st_ta[0]}, misses={st_ta[1]})")

        # 6. Edit regular archive member & rebuild libreg.a -> rescans libreg.a, hits everything else
        mt_reg = (tmp / "libreg.a").stat().st_mtime_ns
        tc.write_text(
            tmp / "reg_a.cc",
            'extern "C" int reg_b_fn();\n'
            'extern "C" int reg_a_fn() { return 333 + reg_b_fn(); }\n'
            'extern "C" int reg_a_extra() { return 11; }\n',
        )
        tc.compile_cxx_bitcode(tmp / "reg_a.cc", tmp / "reg_a.o")
        rebuild_reg_archive()
        ensure_newer_present(tmp / "libreg.a", mt_reg)
        run_index(bins, tmp, ref_manifest, inputs, ["--no-cache"])
        out_reg = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_reg = parse_cache_stats(out_reg)
        assert st_reg is not None and st_reg[1] >= 1 and st_reg[0] > 0, st_reg
        assert_identical_manifest(inc_manifest, ref_manifest, "reg-archive-edit")
        print(f"6. Regular archive edit OK (hits={st_reg[0]}, misses={st_reg[1]})")

        # 7. Warm post-edit (0 misses)
        out_warm2 = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_warm2 = parse_cache_stats(out_warm2)
        assert st_warm2 is not None and st_warm2[1] == 0 and st_warm2[0] > 0, st_warm2
        assert_identical_manifest(inc_manifest, ref_manifest, "warm-post-edit")
        print(f"7. Warm post-edit OK (hits={st_warm2[0]}, misses=0)")

        # 8. Corrupt .scancache fallback (garbage bytes & truncated header)
        scancache.write_bytes(b"NOT_A_VALID_SCANCACHE_PAYLOAD")
        out_bad1 = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_bad1 = parse_cache_stats(out_bad1)
        assert st_bad1 is not None and st_bad1[0] == 0 and st_bad1[1] > 0, st_bad1
        assert scancache.read_bytes()[:8] == b"LLVMSC01"
        assert_identical_manifest(inc_manifest, ref_manifest, "corrupt-garbage")

        scancache.write_bytes(scancache.read_bytes()[:16])
        out_bad2 = run_index(bins, tmp, inc_manifest, inputs, ["--incremental"])
        st_bad2 = parse_cache_stats(out_bad2)
        assert st_bad2 is not None and st_bad2[0] == 0 and st_bad2[1] > 0, st_bad2
        assert_identical_manifest(inc_manifest, ref_manifest, "corrupt-truncated")
        print("8. Corrupt .scancache recovery OK (garbage + truncated)")

        # 9. --no-cache overrides --incremental in both flag orders without modifying scancache
        sc_pre_nc = scancache.stat()
        for flags in (["--incremental", "--no-cache"], ["--no-cache", "--incremental"]):
            out_nc = run_index(bins, tmp, inc_manifest, inputs, flags)
            assert parse_cache_stats(out_nc) is None, f"expected no cache stats for {flags}:\n{out_nc}"
            assert scancache.stat().st_ino == sc_pre_nc.st_ino
            assert scancache.stat().st_mtime_ns == sc_pre_nc.st_mtime_ns
            assert_identical_manifest(inc_manifest, ref_manifest, f"no-cache-{flags}")
        print("9. --no-cache override OK (both flag orders)")

        # 10. Unit deletion (drop & delete extra.o) -> 0 misses for remaining inputs, byte-identical
        (tmp / "extra.o").unlink()
        inputs_reduced = [x for x in inputs if x != "extra.o"]
        run_index(bins, tmp, ref_manifest, inputs_reduced, ["--no-cache"])
        out_del = run_index(bins, tmp, inc_manifest, inputs_reduced, ["--incremental"])
        st_del = parse_cache_stats(out_del)
        assert st_del is not None and st_del[1] == 0 and st_del[0] > 0, st_del
        assert_identical_manifest(inc_manifest, ref_manifest, "unit-deletion")
        assert_no_stray_cache_temps(tmp, "final")
        print(f"10. Unit deletion OK (hits={st_del[0]}, misses=0)")

        test_prod_preferred_weak_and_raw_slice_cache(bins)

        print("PASS: m1_index_incremental (all 10 incremental + FR-025a/b scenarios byte-identical)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def parse_lookup_file(stdout: str, sym: str) -> str:
    m = re.search(rf"^LOOKUP {re.escape(sym)} -> FOUND .* file=(\S+)", stdout, re.M)
    assert m, f"symbol {sym!r} not found in inspect output:\n{stdout}"
    return m.group(1)


def test_prod_preferred_weak_and_raw_slice_cache(bins: tc.BuildBins) -> None:
    """Tests FR-025a production-preferred weak/COMDAT winners & FR-025b raw-slice .scancache."""
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_fr025_"))
    try:
        # 10 units total so editing 1 unit satisfies `cache_misses * 5 < units.size()` (raw-slice).
        tc.write_text(
            tmp / "main.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
@common_sym = external global i32
declare i32 @comdat_weak_fn()
declare i32 @perftest_weak()
declare i32 @weak_non_comdat()
declare i32 @strong_both()
declare i32 @strong_test_over_weak_prod()
declare i32 @test_only_comdat()
declare i32 @hyphen_weak()
declare i32 @fuzz_weak()
declare i32 @extra_0()
declare i32 @extra_1()
declare i32 @extra_2()
declare i32 @extra_3()
declare i32 @ctor_fn()
define i32 @main() {
  %a = call i32 @comdat_weak_fn()
  %ap = call i32 @perftest_weak()
  %b = call i32 @weak_non_comdat()
  %c = call i32 @strong_both()
  %d = call i32 @strong_test_over_weak_prod()
  %e = call i32 @test_only_comdat()
  %f = call i32 @hyphen_weak()
  %g = call i32 @fuzz_weak()
  %h = load i32, ptr @common_sym
  %i0 = call i32 @extra_0()
  %i1 = call i32 @extra_1()
  %i2 = call i32 @extra_2()
  %i3 = call i32 @extra_3()
  %j = call i32 @ctor_fn()
  %s1 = add i32 %a, %b
  %s2 = add i32 %s1, %c
  %s3 = add i32 %s2, %d
  %s4 = add i32 %s3, %e
  %s5 = add i32 %s4, %f
  %s6 = add i32 %s5, %g
  %s7 = add i32 %s6, %h
  %s8 = add i32 %s7, %i0
  %s9 = add i32 %s8, %i1
  %s10 = add i32 %s9, %i2
  %s11 = add i32 %s10, %i3
  %s12 = add i32 %s11, %j
  %s13 = add i32 %s12, %ap
  ret i32 %s13
}
""",
        )
        tc.write_text(
            tmp / "foo_unittest.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
$c_weak = comdat any
$c_test_only = comdat any
@common_sym = common global i32 0, align 4
define linkonce_odr i32 @comdat_weak_fn() comdat($c_weak) { ret i32 1 }
define weak i32 @weak_non_comdat() { ret i32 2 }
define i32 @strong_both() { ret i32 3 }
define i32 @strong_test_over_weak_prod() { ret i32 4 }
define linkonce_odr i32 @test_only_comdat() comdat($c_test_only) { ret i32 5 }
""",
        )
        tc.write_text(
            tmp / "bar_perftest.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
$c_weak = comdat any
define linkonce_odr i32 @comdat_weak_fn() comdat($c_weak) { ret i32 11 }
define weak i32 @perftest_weak() { ret i32 12 }
""",
        )
        tc.write_text(
            tmp / "helper-test.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
define weak i32 @hyphen_weak() { ret i32 20 }
""",
        )
        tc.write_text(
            tmp / "init_fuzztest.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
define weak i32 @fuzz_weak() { ret i32 21 }
""",
        )
        tc.write_text(
            tmp / "prod.ll",
            """target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
$c_weak = comdat any
@common_sym = common global i32 0, align 4
define linkonce_odr i32 @comdat_weak_fn() comdat($c_weak) { ret i32 100 }
define weak i32 @weak_non_comdat() { ret i32 101 }
define weak i32 @perftest_weak() { ret i32 106 }
define i32 @strong_both() { ret i32 102 }
define weak i32 @strong_test_over_weak_prod() { ret i32 103 }
define weak i32 @hyphen_weak() { ret i32 104 }
define weak i32 @fuzz_weak() { ret i32 105 }
""",
        )
        for idx in range(4):
            tc.write_text(
                tmp / f"extra_{idx}.ll",
                f"""target datalayout = "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-linux-gnu"
define i32 @extra_{idx}() {{ ret i32 {200 + idx} }}
""",
            )
        tc.write_text(
            tmp / "ctor_mod.cc",
            'static volatile int g_c = 0;\n'
            '__attribute__((constructor(200))) static void init_c() { g_c = 7; }\n'
            'extern "C" int ctor_fn() { return g_c; }\n',
        )
        tc.compile_cxx_bitcode(tmp / "ctor_mod.cc", tmp / "ctor_mod.o")

        # Intentionally place test objects BEFORE prod.ll.
        inputs = [
            "main.ll",
            "foo_unittest.ll",
            "bar_perftest.ll",
            "helper-test.ll",
            "init_fuzztest.ll",
            "prod.ll",
            "extra_0.ll",
            "extra_1.ll",
            "extra_2.ll",
            "extra_3.ll",
            "ctor_mod.o",
        ]
        ref_m = tmp / "fr025_ref.llvmvm.manifest"
        inc_m = tmp / "fr025_inc.llvmvm.manifest"
        run_index(bins, tmp, ref_m, inputs, ["--no-cache"])
        out_c = run_index(bins, tmp, inc_m, inputs, ["--incremental"])
        st_c = parse_cache_stats(out_c)
        assert st_c is not None and st_c[0] == 0 and st_c[1] == len(inputs), st_c
        assert_identical_manifest(inc_m, ref_m, "fr025-cold")

        syms = [
            "comdat_weak_fn",
            "perftest_weak",
            "weak_non_comdat",
            "common_sym",
            "strong_both",
            "strong_test_over_weak_prod",
            "test_only_comdat",
            "hyphen_weak",
            "fuzz_weak",
        ]
        insp = tc.run_cmd(
            [str(bins.llvmvm_index), "--inspect", str(inc_m), *[x for s in syms for x in ("--lookup", s)]]
        ).stdout
        assert parse_lookup_file(insp, "comdat_weak_fn") == "prod.ll", insp
        assert parse_lookup_file(insp, "perftest_weak") == "prod.ll", insp
        assert parse_lookup_file(insp, "weak_non_comdat") == "prod.ll", insp
        assert parse_lookup_file(insp, "common_sym") == "prod.ll", insp
        assert parse_lookup_file(insp, "strong_both") == "foo_unittest.ll", insp
        assert parse_lookup_file(insp, "strong_test_over_weak_prod") == "foo_unittest.ll", insp
        assert parse_lookup_file(insp, "test_only_comdat") == "foo_unittest.ll", insp
        assert parse_lookup_file(insp, "hyphen_weak") == "helper-test.ll", insp
        assert parse_lookup_file(insp, "fuzz_weak") == "init_fuzztest.ll", insp
        print("11. FR-025a production-preferred weak/COMDAT/common winners OK")

        # Edit 1 of 11 units (raw-slice fast path: 1 * 5 < 11) + update ctor priority 200 -> 150.
        mt_ctor = (tmp / "ctor_mod.o").stat().st_mtime_ns
        tc.write_text(
            tmp / "ctor_mod.cc",
            'static volatile int g_c = 0;\n'
            '__attribute__((constructor(150))) static void init_c() { g_c = 9; }\n'
            'extern "C" int ctor_fn() { return g_c; }\n'
            'extern "C" int ctor_added() { return 12; }\n',
        )
        tc.compile_cxx_bitcode(tmp / "ctor_mod.cc", tmp / "ctor_mod.o")
        ensure_newer_present(tmp / "ctor_mod.o", mt_ctor)
        run_index(bins, tmp, ref_m, inputs, ["--no-cache"])
        out_r1 = run_index(bins, tmp, inc_m, inputs, ["--incremental"])
        st_r1 = parse_cache_stats(out_r1)
        assert st_r1 is not None and st_r1[0] == len(inputs) - 1 and st_r1[1] == 1, st_r1
        assert_identical_manifest(inc_m, ref_m, "fr025-raw-slice-ctor")

        # 3rd run reloads raw-slice .scancache cleanly with 0 misses and byte-identical manifest.
        out_r2 = run_index(bins, tmp, inc_m, inputs, ["--incremental"])
        st_r2 = parse_cache_stats(out_r2)
        assert st_r2 is not None and st_r2[0] == len(inputs) and st_r2[1] == 0, st_r2
        assert_identical_manifest(inc_m, ref_m, "fr025-raw-slice-warm")
        insp2 = tc.run_cmd(
            [str(bins.llvmvm_index), "--inspect", str(inc_m), "--list-ctors", "--lookup", "comdat_weak_fn"]
        ).stdout
        assert parse_lookup_file(insp2, "comdat_weak_fn") == "prod.ll", insp2
        assert "prio=150" in insp2, insp2
        assert_no_stray_cache_temps(tmp, "fr025")
        print(f"12. FR-025b raw-slice .scancache + ctor re-serialize OK (hits={st_r1[0]}, misses={st_r1[1]})")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
