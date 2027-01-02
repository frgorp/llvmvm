#!/usr/bin/env python3
"""M3 Regression: --gtest_filter and subprocess-role selective test-registration ctor pruning."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


ALL_CTORS = {
    "runtime", "helper_suite", "hyphen_test", "prio200",
    "foo_ut", "bar_ut", "baz_bt", "renamed_api",
    "split_param_test", "split_param_inst", "data_test", "abstract_tests",
    "anon_prefix_ut",
}
BASE_CTORS = {"runtime", "helper_suite", "hyphen_test", "prio200"}


def run_case(
    bins: tc.BuildBins,
    manifest: Path,
    tmp: Path,
    name: str,
    vm_flags: list[str],
    guest_args: list[str],
    expected: set[str],
    extra_env: dict[str, str] | None = None,
    tier: int = 1,
    expected_dep: int = 77,
) -> None:
    _, _, env = tc.make_session_env(tmp, session_id=f"prune-{name}")
    if extra_env:
        env.update(extra_env)
    cmd = [
        str(bins.llvmvm), "run", f"--tier={tier}", "--no-cache",
        *vm_flags, str(manifest), "--", *guest_args,
    ]
    res = tc.run_cmd(cmd, env=env)
    out = res.stdout.strip()
    assert out.startswith("ctors=") and ";dep=" in out, f"[{name}] unexpected stdout: {out!r}"
    ctors_part, dep_part = out.split(";dep=", 1)
    got = {tok for tok in ctors_part[6:].split(",") if tok}
    got_dep = int(dep_part)
    print(f"[{name}] got={sorted(got)} dep={got_dep}")
    assert got_dep == expected_dep, f"[{name}] dep mismatch: expected {expected_dep}, got {got_dep}"
    assert got == expected, f"[{name}] ctor mismatch!\n  expected: {sorted(expected)}\n  got:      {sorted(got)}"


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_gtest_prune_"))
    try:
        # Shared POD ctor log (zero-init in .bss so prio=200 ctor can write safely!)
        tc.write_text(
            tmp / "runtime_lib.cc",
            r"""#include <cstring>
extern "C" char g_ctor_log[512];
char g_ctor_log[512];

extern "C" void log_ctor(const char* tag) {
  if (g_ctor_log[0] != '\0') {
    std::strncat(g_ctor_log, ",", sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
  }
  std::strncat(g_ctor_log, tag, sizeof(g_ctor_log) - std::strlen(g_ctor_log) - 1);
}

__attribute__((constructor)) static void ctor_runtime() {
  log_ctor("runtime");
}
""",
        )

        # Support test-suite helper (_test_suite.o): MUST NEVER be pruned!
        tc.write_text(
            tmp / "helper_test_suite.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_helper_suite() { log_ctor("helper_suite"); }
""",
        )

        # Hyphenated runtime support file (-test.o, e.g. gtest-death-test.o): MUST NEVER be pruned!
        tc.write_text(
            tmp / "death-test.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_hyphen_test() { log_ctor("hyphen_test"); }
""",
        )

        # High-priority (< 65535) ctor inside a *_unittest.o: MUST NEVER be pruned!
        tc.write_text(
            tmp / "prio_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor(200))) static void ctor_prio200() { log_ctor("prio200"); }
extern "C" void PrioOnlySuite_Test() {}
""",
        )

        # Default-priority (65535) test-registration modules.
        # foo_unittest calls bar_helper() inside its ctor so bar_unittest is loaded as a
        # dependency even when pruned — verifying excluded modules' ctors stay unregistered!
        tc.write_text(
            tmp / "foo_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
extern "C" int bar_helper();
extern "C" int g_foo_saw_bar;
int g_foo_saw_bar = 0;
__attribute__((constructor)) static void ctor_foo() {
  g_foo_saw_bar = bar_helper();
  if (g_foo_saw_bar == 77) {
    log_ctor("foo_ut");
  }
}
extern "C" void FooSuite_TestAlpha() {}
""",
        )
        tc.write_text(
            tmp / "bar_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_bar() { log_ctor("bar_ut"); }
extern "C" int bar_helper() { return 77; }
extern "C" void BarSuite_TestBeta() {}
""",
        )
        tc.write_text(
            tmp / "baz_browsertest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_baz() { log_ctor("baz_bt"); }
extern "C" void BazSuite_TestGamma() {}
""",
        )
        # File name intentionally does NOT mention SpecialWidget -> tests manifest symbol matching!
        tc.write_text(
            tmp / "renamed_apitest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_renamed() { log_ctor("renamed_api"); }
extern "C" void SpecialWidgetApiTest_Run() {}
""",
        )

        # FR-023c: Split TEST_P (*_test.o) + INSTANTIATE_TEST_SUITE_P (*_unittest.o).
        # If *_test.o were not treated as a test-registration file, its ctor would run
        # even for unrelated --gtest_filter / --gtest_list_tests runs and leave an
        # uninstantiated parameterized suite.
        tc.write_text(
            tmp / "split_param_test.cc",
            r"""extern "C" void log_ctor(const char* tag);
extern "C" bool g_split_param_registered;
bool g_split_param_registered = false;
__attribute__((constructor)) static void ctor_split_param_test() {
  g_split_param_registered = true;
  log_ctor("split_param_test");
}
extern "C" void SplitParamSuite_Case() {}
""",
        )
        tc.write_text(
            tmp / "split_param_inst_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
extern "C" bool g_split_param_instantiated;
bool g_split_param_instantiated = false;
__attribute__((constructor)) static void ctor_split_param_inst() {
  g_split_param_instantiated = true;
  log_ctor("split_param_inst");
}
extern "C" void SplitParamSuite_Instantiation() {}
""",
        )
        tc.write_text(
            tmp / "sample_datatest.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_data_test() { log_ctor("data_test"); }
extern "C" void DataSuite_Test() {}
""",
        )
        tc.write_text(
            tmp / "abstract_tests.cc",
            r"""extern "C" void log_ctor(const char* tag);
__attribute__((constructor)) static void ctor_abstract_tests() { log_ctor("abstract_tests"); }
extern "C" void AbstractSuite_Test() {}
""",
        )

        # Anonymous-namespace fixture with extra suffix word (mirrors
        # template_url_service_util_unittest.cc defining TemplateURLServiceUtilLoadTest).
        tc.write_text(
            tmp / "sample_widget_util_unittest.cc",
            r"""extern "C" void log_ctor(const char* tag);
namespace {
__attribute__((constructor)) void ctor_anon_prefix_ut() { log_ctor("anon_prefix_ut"); }
}
""",
        )

        tc.write_text(
            tmp / "main.cc",
            r"""#include <cstdio>
#include <cstring>
extern "C" char g_ctor_log[512];
extern "C" int bar_helper();
extern "C" bool g_split_param_registered;
extern "C" bool g_split_param_instantiated;
int main(int argc, char** argv) {
  bool listing = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--gtest_list_tests") == 0) listing = true;
  }
  if (listing && g_split_param_registered && !g_split_param_instantiated) {
    std::fprintf(stderr, "UninstantiatedParameterizedTestSuite<SplitParamSuite>\n");
    return 1;
  }
  std::printf("ctors=%s;dep=%d\n", g_ctor_log, bar_helper());
  return 0;
}
""",
        )

        names = [
            "main",
            "runtime_lib",
            "helper_test_suite",
            "death-test",
            "prio_unittest",
            "foo_unittest",
            "bar_unittest",
            "baz_browsertest",
            "renamed_apitest",
            "split_param_test",
            "split_param_inst_unittest",
            "sample_datatest",
            "abstract_tests",
            "sample_widget_util_unittest",
        ]
        objs = [tc.compile_cxx_bitcode(tmp / f"{n}.cc", tmp / f"{n}.o") for n in names]

        manifest = tmp / "gtest_prune.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            *[str(o) for o in objs],
            "-lstdc++",
        ])

        # 0. No --gtest_filter -> runs all ctors
        run_case(bins, manifest, tmp, "no-filter", [], [], ALL_CTORS)

        # 1. Single suite filter -> prunes unrelated *_unittest / *_browsertest / *_apitest
        #    (bar_unittest is still loaded as a dependency of foo_unittest & main, without running ctor_bar!)
        run_case(bins, manifest, tmp, "foo-only", [], ["--gtest_filter=FooSuite.*"], BASE_CTORS | {"foo_ut"})

        # 1b. Same filter under --tier=0 (non-Tier1Only branch)
        run_case(bins, manifest, tmp, "foo-tier0", [], ["--gtest_filter=FooSuite.*"], BASE_CTORS | {"foo_ut"}, tier=0)

        # 2. Symbol-name match (file is renamed_apitest.o, symbol is SpecialWidgetApiTest_Run)
        run_case(bins, manifest, tmp, "symbol-match", [], ["--gtest_filter=SpecialWidgetApiTest.Run"], BASE_CTORS | {"renamed_api"})

        # 2b. Space-separated, case-insensitive --gtest_filter
        run_case(bins, manifest, tmp, "symbol-space-ci", [], ["--gtest_filter", "specialwidgetapitest.run"], BASE_CTORS | {"renamed_api"})

        # 2c. Parameterized gtest filter (Instantiation/Suite.Case/0)
        run_case(bins, manifest, tmp, "param-suite", [], ["--gtest_filter=All/BazSuite.TestGamma/0"], BASE_CTORS | {"baz_bt"})

        # 3. Multi-pattern positive filter with negative exclusion suffix
        run_case(
            bins, manifest, tmp, "multi-neg", [],
            ["--gtest_filter=FooSuite.*:BazSuite.*-BarSuite.Noise"],
            BASE_CTORS | {"foo_ut", "baz_bt"},
        )

        # 3b. Negative-only filter (no positive patterns) -> runs all ctors
        run_case(bins, manifest, tmp, "neg-only", [], ["--gtest_filter=-BarSuite.*"], ALL_CTORS)

        # 4. Catch-all wildcards -> run all ctors
        run_case(bins, manifest, tmp, "catchall-star", [], ["--gtest_filter=*"], ALL_CTORS)
        run_case(bins, manifest, tmp, "catchall-dot", [], ["--gtest_filter=*.*"], ALL_CTORS)
        run_case(bins, manifest, tmp, "catchall-mixed", [], ["--gtest_filter=FooSuite.*:*"], ALL_CTORS)

        # 5. Discovery respects positive filters; only consult the launcher's hint
        # when no explicit filter was supplied. Unfiltered discovery remains complete.
        run_case(bins, manifest, tmp, "list-all", [], ["--gtest_list_tests"], ALL_CTORS)
        hint = {"LLVMVM_GTEST_FILTER_HINT": "BarSuite.*"}
        run_case(
            bins, manifest, tmp, "list-filtered", [],
            ["--gtest_filter=FooSuite.*", "--gtest_list_tests"],
            BASE_CTORS | {"foo_ut"}, extra_env=hint,
        )
        run_case(
            bins, manifest, tmp, "list-hint", [], ["--gtest_list_tests"],
            BASE_CTORS | {"bar_ut"}, extra_env=hint,
        )
        run_case(
            bins, manifest, tmp, "list-wildcard", [],
            ["--gtest_list_tests", "--gtest_filter=*"], ALL_CTORS, extra_env=hint,
        )
        run_case(bins, manifest, tmp, "ignore-hint", [], [], ALL_CTORS, extra_env=hint)

        # 5b. FR-023c: Split TEST_P (*_test.o) + INSTANTIATE_TEST_SUITE_P (*_unittest.o)
        #     Both are pruned under unrelated filters (no UninstantiatedParameterizedTestSuite),
        #     and both are kept when filtering for SplitParamSuite.*!
        run_case(
            bins, manifest, tmp, "split-param-kept", [],
            ["--gtest_filter=SplitParamSuite.*", "--gtest_list_tests"],
            BASE_CTORS | {"split_param_test", "split_param_inst"},
        )
        run_case(
            bins, manifest, tmp, "split-param-pruned-hint", [],
            ["--gtest_list_tests"],
            BASE_CTORS | {"foo_ut"},
            extra_env={"LLVMVM_GTEST_FILTER_HINT": "FooSuite.*"},
        )

        # 5c. FR-027: --gtest_flagfile=<path> and --gtest_flagfile <path>
        #     (CRLF, blank lines, last --gtest_filter wins, missing file ignored)
        flagfile = tmp / "gtest.flags"
        tc.write_text(flagfile, "\r\n--gtest_filter=BarSuite.*\r\n\r\n--gtest_filter=FooSuite.*\r\n")
        run_case(
            bins, manifest, tmp, "flagfile-eq", [],
            [f"--gtest_flagfile={flagfile}"],
            BASE_CTORS | {"foo_ut"},
        )
        run_case(
            bins, manifest, tmp, "flagfile-space", [],
            ["--gtest_flagfile", str(flagfile)],
            BASE_CTORS | {"foo_ut"},
        )
        run_case(
            bins, manifest, tmp, "flagfile-overridden", [],
            [f"--gtest_flagfile={flagfile}", "--gtest_filter=BazSuite.*"],
            BASE_CTORS | {"baz_bt"},
        )
        run_case(
            bins, manifest, tmp, "flagfile-missing", [],
            [f"--gtest_flagfile={tmp / 'does_not_exist.flags'}"],
            ALL_CTORS,
        )
        flagfile_wild = tmp / "gtest_wild.flags"
        tc.write_text(flagfile_wild, "--gtest_filter=*\n")
        run_case(
            bins, manifest, tmp, "flagfile-wildcard-blocks-hint", [],
            ["--gtest_list_tests", f"--gtest_flagfile={flagfile_wild}"],
            ALL_CTORS,
            extra_env=hint,
        )
        # 5d. Anonymous-namespace suite whose stem starts with the test file stem
        #     (e.g. SampleWidgetUtilLoadTest inside sample_widget_util_unittest.o).
        flagfile_anon = tmp / "gtest_anon.flags"
        tc.write_text(flagfile_anon, "--gtest_filter=SampleWidgetUtilLoadTest.Case")
        run_case(
            bins, manifest, tmp, "anon-fixture-prefix-flagfile", [],
            [f"--gtest_flagfile={flagfile_anon}"],
            BASE_CTORS | {"anon_prefix_ut"},
        )
        run_case(
            bins, manifest, tmp, "anon-fixture-midword-pruned", [],
            ["--gtest_filter=SampleWidgetUtilityTest.*"],
            BASE_CTORS,
        )

        # 6a. CLI opt-out --no-gtest-ctor-prune -> runs all ctors
        run_case(
            bins, manifest, tmp, "cli-opt-out", ["--no-gtest-ctor-prune"],
            ["--gtest_filter=FooSuite.*"],
            ALL_CTORS,
        )

        # 6b. Env opt-out LLVMVM_NO_GTEST_CTOR_PRUNE=1 -> runs all ctors
        run_case(
            bins, manifest, tmp, "env-opt-out", [],
            ["--gtest_filter=FooSuite.*"],
            ALL_CTORS,
            extra_env={"LLVMVM_NO_GTEST_CTOR_PRUNE": "1"},
        )

        # 7. Subprocess child roles -> prune ALL default-prio test ctors
        run_case(bins, manifest, tmp, "role-zygote", [], ["--type=zygote"], BASE_CTORS)
        run_case(bins, manifest, tmp, "role-renderer", [], ["--type=renderer"], BASE_CTORS)
        run_case(bins, manifest, tmp, "role-gpu", [], ["--type=gpu-process"], BASE_CTORS)
        run_case(bins, manifest, tmp, "role-utility", [], ["--type=utility"], BASE_CTORS)

        print("PASS: m3_gtest_ctor_prune (all 27 gtest_filter, gtest_flagfile, split TEST_P, anon prefix & subprocess-role pruning cases verified)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
