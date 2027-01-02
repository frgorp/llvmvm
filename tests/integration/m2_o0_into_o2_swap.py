#!/usr/bin/env python3
"""M2 Regression: -O0 -g0 bitcode swapped into -O2 -g1 live process + sequential 3-TU swap with shared linkonce_odr templates."""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def wait_state(path: Path, pred, desc: str, timeout: float = 15.0) -> dict:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        if path.exists():
            try:
                last = json.loads(path.read_text())
                if pred(last):
                    return last
            except Exception:
                pass
        time.sleep(0.04)
    raise TimeoutError(f"Timed out waiting for {desc}; last={last}")


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_o0_into_o2_"))
    proc = None
    try:
        # Shared header with template helpers that get emitted as linkonce_odr in all 3 TUs
        # (and extra un-inlined linkonce_odr helpers at -O0!).
        tc.write_text(
            tmp / "shared.h",
            r"""#pragma once
#include <cstdint>
#include <string>
#include <vector>

template <typename T>
struct Accumulator {
  T bias;
  T apply(T x) const { return (x + bias) * 2; }
  std::size_t vec_len(int n) const {
    std::vector<T> v(static_cast<std::size_t>(n), bias);
    return v.size();
  }
};

struct Widget {
  int32_t width;
  int32_t height;
  int32_t area() const { return width * height; }
};

namespace demo {
template <typename T>
struct InlinedBox {
  T storage;
  int64_t checksum() const { return storage.sum(); }
};

struct SmallVal {
  uint64_t a;
  int64_t sum() const { return static_cast<int64_t>(a); }
};

struct BigVal {
  uint64_t a;
  uint64_t b;
  uint64_t c;
  int64_t sum() const { return static_cast<int64_t>(a + b + c); }
};
}  // namespace demo

extern "C" int64_t tu1_eval(int64_t x);
extern "C" int64_t tu2_eval(int64_t x);
extern "C" int64_t tu3_eval(int64_t x);
extern "C" int64_t tu4_eval(int64_t x);
extern const char kSplitIdentityKey[];
extern "C" const char* tu4_key_ptr();
""",
        )

        def write_tu(name: str, bias: int, add: int, extra: int) -> Path:
            p = tmp / f"{name}.cc"
            fn = name.split("_")[0] + "_eval"
            tc.write_text(
                p,
                f"""#include "shared.h"
extern "C" int64_t {fn}(int64_t x) {{
  Accumulator<int64_t> acc{{{bias}}};
  Widget w{{3, 4}};
  return acc.apply(x) + static_cast<int64_t>(acc.vec_len(2)) + w.area() + {add} + {extra};
}}
""",
            )
            return p

        # v1: compiled with Chromium-like -O2 -g1 -flto=thin -fsplit-lto-unit
        tu1_v1 = tc.compile_cxx_bitcode(
            write_tu("tu1_v1", 1, 10, 0), tmp / "tu1.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )
        tu2_v1 = tc.compile_cxx_bitcode(
            write_tu("tu2_v1", 2, 20, 0), tmp / "tu2.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )
        tu3_v1 = tc.compile_cxx_bitcode(
            write_tu("tu3_v1", 3, 30, 0), tmp / "tu3.o",
            opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"],
        )

        # v2: compiled with -O0 -g0 -fno-split-lto-unit -fno-whole-program-vtables (emits extra linkonce_odr!)
        fast_o0 = ["-g0", "-fno-split-lto-unit", "-fno-whole-program-vtables", f"-I{tmp}"]
        tu1_v2 = tc.compile_cxx_bitcode(
            write_tu("tu1_v2", 1, 10, 100), tmp / "tu1_v2.o", opt_level="-O0", extra_flags=fast_o0
        )
        tu2_v2 = tc.compile_cxx_bitcode(
            write_tu("tu2_v2", 2, 20, 200), tmp / "tu2_v2.o", opt_level="-O0", extra_flags=fast_o0
        )
        tu3_v2 = tc.compile_cxx_bitcode(
            write_tu("tu3_v2", 3, 30, 300), tmp / "tu3_v2.o", opt_level="-O0", extra_flags=fast_o0
        )

        # v3: fast -O2 -g0 (matching default fast-local compile-and-swap flags!)
        fast_o2 = ["-g0", "-fno-split-lto-unit", "-fno-whole-program-vtables", f"-I{tmp}"]
        tu1_v3 = tc.compile_cxx_bitcode(
            write_tu("tu1_v3", 1, 10, 1000), tmp / "tu1_v3.o", opt_level="-O2", extra_flags=fast_o2
        )
        tu2_v3 = tc.compile_cxx_bitcode(
            write_tu("tu2_v3", 2, 20, 2000), tmp / "tu2_v3.o", opt_level="-O2", extra_flags=fast_o2
        )
        tu3_v3 = tc.compile_cxx_bitcode(
            write_tu("tu3_v3", 3, 30, 3000), tmp / "tu3_v3.o", opt_level="-O2", extra_flags=fast_o2
        )

        # FR-020 regression TU (`tu_split`):
        # - Exercises `-fsplit-lto-unit` + `-O2` -> `-O0` swaps with:
        #   1. Colliding non-std template instantiations (`demo::InlinedBox<BigVal>` 24B vs
        #      `demo::InlinedBox<SmallVal>` 8B) emitted in opposite order under `-O2` vs `-O0`
        #      with `-gsimple-template-names`.
        #   2. Abstract base class (`AbstractMixin`, no key function) whose `_ZTV` is elided
        #      at `-O2` (ctor inlined + dead vptr store eliminated), then newly emitted in `#1`
        #      and referenced from `#0` under `-O0 -fsplit-lto-unit`!
        def write_split_tu(
            name: str, delta: int, reverse_box_order: bool, key_str: str
        ) -> Path:
            p = tmp / f"{name}.cc"
            if not reverse_box_order:
                box_helpers = """
__attribute__((noinline)) int64_t use_big_box(const demo::InlinedBox<demo::BigVal>& b) {
  return b.checksum();
}
__attribute__((noinline)) int64_t use_small_box(const demo::InlinedBox<demo::SmallVal>& s) {
  return s.checksum();
}
"""
            else:
                box_helpers = """
__attribute__((noinline)) int64_t use_small_box(const demo::InlinedBox<demo::SmallVal>& s) {
  return s.checksum();
}
__attribute__((noinline)) int64_t use_big_box(const demo::InlinedBox<demo::BigVal>& b) {
  return b.checksum();
}
"""
            tc.write_text(
                p,
                f"""#include "shared.h"

extern const char kSplitIdentityKey[] = "{key_str}";

extern "C" const char* tu4_key_ptr() {{
  return kSplitIdentityKey;
}}

struct AbstractMixin {{
  AbstractMixin() = default;
  virtual ~AbstractMixin() = default;
  virtual int64_t pure_compute(int64_t x) const = 0;
  virtual int64_t mixin_trace() const {{ return 7; }}
}};

struct ConcreteImpl final : public AbstractMixin {{
  int64_t delta;
  explicit ConcreteImpl(int64_t d) : delta(d) {{}}
  int64_t pure_compute(int64_t x) const override {{ return x + delta; }}
}};

__attribute__((noinline)) int64_t dispatch_mixin(const AbstractMixin* m, int64_t x) {{
  return m->pure_compute(x) + m->mixin_trace();
}}
{box_helpers}
extern "C" int64_t tu4_eval(int64_t x) {{
  ConcreteImpl impl({delta});
  demo::InlinedBox<demo::BigVal> big{{{{1, 2, 3}}}};
  demo::InlinedBox<demo::SmallVal> small{{{{4}}}};
  return dispatch_mixin(&impl, x) + use_big_box(big) + use_small_box(small);
}}
""",
            )
            return p

        split_o2_flags = ["-g1", "-gsimple-template-names", "-fvisibility=hidden", f"-I{tmp}"]
        split_o0_flags = ["-g0", "-gsimple-template-names", "-fvisibility=hidden", f"-I{tmp}"]
        tu4_v1 = tc.compile_cxx_bitcode(
            write_split_tu("tu4_v1", 10, reverse_box_order=False, key_str="IdentityKeyV1"),
            tmp / "tu_split.o",
            opt_level="-O2",
            extra_flags=split_o2_flags,
        )
        # Gen 2 keeps kSplitIdentityKey unchanged -> must preserve pointer identity with main.cc!
        tu4_v2 = tc.compile_cxx_bitcode(
            write_split_tu("tu4_v2", 110, reverse_box_order=True, key_str="IdentityKeyV1"),
            tmp / "tu_split_v2.o",
            opt_level="-O0",
            extra_flags=split_o0_flags,
        )
        # Gen 3 edits kSplitIdentityKey -> must version it fresh so updated value takes effect!
        tu4_v3 = tc.compile_cxx_bitcode(
            write_split_tu("tu4_v3", 210, reverse_box_order=True, key_str="IdentityKeyV3"),
            tmp / "tu_split_v3.o",
            opt_level="-O0",
            extra_flags=split_o0_flags,
        )

        tc.write_text(
            tmp / "main.cc",
            r"""#include "shared.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::string path = argv[1];
  std::string tmp_p = path + ".tmp";
  std::signal(SIGTERM, on_sig);
  while (!g_stop.load()) {
    const char* kp = tu4_key_ptr();
    std::ofstream ofs(tmp_p);
    ofs << "{\"t1\":" << tu1_eval(5)
        << ",\"t2\":" << tu2_eval(5)
        << ",\"t3\":" << tu3_eval(5)
        << ",\"t4\":" << tu4_eval(5)
        << ",\"key_same\":" << (kp == kSplitIdentityKey ? "true" : "false")
        << ",\"key_val\":\"" << kp << "\"}\n";
    ofs.close();
    std::rename(tmp_p.c_str(), path.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return 0;
}
""",
        )
        main_o = tc.compile_cxx_bitcode(
            tmp / "main.cc", tmp / "main.o", opt_level="-O2", extra_flags=["-g1", f"-I{tmp}"]
        )

        manifest = tmp / "o0o2.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(tu1_v1), str(tu2_v1), str(tu3_v1), str(tu4_v1),
            "-lstdc++",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-o0-o2")
        state_file = tmp / "state.json"
        merged_env = os.environ.copy()
        merged_env.update(env)
        proc = subprocess.Popen(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest), "--", str(state_file)],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1)
        pid = procs[0]["pid"]

        # Expected v1: t1=36, t2=48, t3=60, t4=(5+10+7)+(1+2+3)+4=32
        wait_state(
            state_file,
            lambda s: s == {
                "t1": 36, "t2": 48, "t3": 60, "t4": 32,
                "key_same": True, "key_val": "IdentityKeyV1",
            },
            "v1 (-O2 -g1)",
        )

        # 1. Sequential 3-TU swap with -O0 -g0 bitcode (shared linkonce_odr templates!)
        for mod_id, obj in [("tu1.o#0", tu1_v2), ("tu2.o#0", tu2_v2), ("tu3.o#0", tu3_v2)]:
            r = tc.run_cmd(
                [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", mod_id, str(obj)],
                env=env,
            )
            print(f"Sequential -O0 -g0 swap {mod_id}: {r.stdout.strip()}")
        wait_state(
            state_file,
            lambda s: s == {
                "t1": 136, "t2": 248, "t3": 360, "t4": 32,
                "key_same": True, "key_val": "IdentityKeyV1",
            },
            "v2 (-O0 -g0 sequential)",
        )

        # 2. Atomic 3-TU batch swap with -O2 -g0 bitcode (gen 3!)
        r_batch = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "swap", "--pid", str(pid),
                "--module", "tu1.o#0", str(tu1_v3),
                "--module", "tu2.o#0", str(tu2_v3),
                "--module", "tu3.o#0", str(tu3_v3),
            ],
            env=env,
        )
        print(f"Atomic 3-TU -O2 -g0 batch swap: {r_batch.stdout.strip()}")
        wait_state(
            state_file,
            lambda s: s == {
                "t1": 1036, "t2": 2048, "t3": 3060, "t4": 32,
                "key_same": True, "key_val": "IdentityKeyV1",
            },
            "v3 (-O2 -g0 atomic batch)",
        )

        # 3. FR-020 + FR-022c: -O0 -fsplit-lto-unit swap introducing abstract-base
        #    `_ZTV13AbstractMixin` in `#1`, reversed `-gsimple-template-names` `demo::InlinedBox`
        #    emission order, AND unchanged external RO constant `kSplitIdentityKey` (preserving
        #    cross-TU pointer identity `tu4_key_ptr() == kSplitIdentityKey`!).
        insp_pre = tc.parse_json_from_output(
            tc.run_cmd(
                [str(bins.llvmvm_ctl), "inspect", str(pid), "--symbol", "_ZTV13AbstractMixin"],
                env=env,
            ).stdout
        )
        assert isinstance(insp_pre, dict) and insp_pre.get("found") is False, (
            f"Expected _ZTV13AbstractMixin elided in -O2 gen 1, got: {insp_pre}"
        )

        r_split_v2 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--json",
                "--module", "tu_split.o#0", str(tu4_v2),
            ],
            env=env,
        )
        split_v2_json = tc.parse_json_from_output(r_split_v2.stdout)
        print(f"FR-020 split-LTO -O0 gen 2 swap: {split_v2_json}")
        assert isinstance(split_v2_json, list) and len(split_v2_json) == 1
        assert split_v2_json[0].get("ok") is True
        wait_state(
            state_file,
            lambda s: s == {
                "t1": 1036, "t2": 2048, "t3": 3060, "t4": 132,
                "key_same": True, "key_val": "IdentityKeyV1",
            },
            "tu_split v2 (-O0 -fsplit-lto-unit + preserved kSplitIdentityKey pointer identity)",
        )

        insp_v2 = tc.parse_json_from_output(
            tc.run_cmd(
                [str(bins.llvmvm_ctl), "inspect", str(pid), "--symbol", "_ZTV13AbstractMixin"],
                env=env,
            ).stdout
        )
        assert isinstance(insp_v2, dict) and insp_v2.get("found") is True, (
            f"Expected _ZTV13AbstractMixin registered after gen 2 swap, got: {insp_v2}"
        )
        ztv_addr_v2 = insp_v2.get("canonical_addr")
        assert ztv_addr_v2 and ztv_addr_v2 != "0x0", (
            f"Expected non-null canonical_addr for _ZTV13AbstractMixin, got: {insp_v2}"
        )

        # Gen 3 swap of the same `-O0 -fsplit-lto-unit` TU must hit `#1` validation-only
        # fast path, keep `_ZTV13AbstractMixin` pinned at the exact same address, AND
        # version the edited `kSplitIdentityKey` ("IdentityKeyV3") immediately!
        r_split_v3 = tc.run_cmd(
            [
                str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--json",
                "--module", "tu_split.o#0", str(tu4_v3),
            ],
            env=env,
        )
        split_v3_json = tc.parse_json_from_output(r_split_v3.stdout)
        print(f"FR-020 split-LTO -O0 gen 3 swap: {split_v3_json}")
        assert isinstance(split_v3_json, list) and len(split_v3_json) == 1
        assert split_v3_json[0].get("ok") is True
        v3_mods = split_v3_json[0].get("swapped_modules", [])
        assert "tu_split.o#1" not in v3_mods, (
            f"Expected tu_split.o#1 to hit validation_only on gen 3, got swapped_modules={v3_mods}"
        )
        wait_state(
            state_file,
            lambda s: s == {
                "t1": 1036, "t2": 2048, "t3": 3060, "t4": 232,
                "key_same": False, "key_val": "IdentityKeyV3",
            },
            "tu_split v3 (-O0 -fsplit-lto-unit gen 3 + edited kSplitIdentityKey versioned)",
        )

        insp_v3 = tc.parse_json_from_output(
            tc.run_cmd(
                [str(bins.llvmvm_ctl), "inspect", str(pid), "--symbol", "_ZTV13AbstractMixin"],
                env=env,
            ).stdout
        )
        assert isinstance(insp_v3, dict) and insp_v3.get("canonical_addr") == ztv_addr_v2, (
            f"Expected invariant _ZTV13AbstractMixin address {ztv_addr_v2}, got: {insp_v3}"
        )

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=10)
        assert proc.returncode == 0, f"Process exited rc={proc.returncode}\nstderr={err}"
        print(
            "PASS: m2_o0_into_o2_swap (-O0 -g0 sequential 3-TU + -O2 -g0 batch + "
            "FR-020 template-collision & split-LTO abstract-base _ZTV gen2/gen3 OK)"
        )
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
