#!/usr/bin/env python3
"""M1/M4 Adversarial Test: True lazy-on-first-call function stubs (SysV ABI, varargs %al, EH, vtable non-materialization, 32-thread first-call race)."""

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


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_lazy_stubs_"))
    proc = None
    try:
        # 1. Cold module referenced ONLY via vtable slot (must NOT materialize until called!)
        tc.write_text(
            tmp / "cold_mod.cc",
            r"""
#include <cstdint>
extern "C" int64_t cold_vtable_impl(int64_t x) {
  return x * 100 + 77;
}
""",
        )

        # 2. Hot vtable module referencing cold_vtable_impl in its vtable-dispatched method
        tc.write_text(
            tmp / "poly.h",
            r"""#pragma once
#include <cstdint>
struct Poly {
  virtual ~Poly() = default;
  virtual int64_t hot_call(int64_t x) const = 0;
  virtual int64_t cold_call(int64_t x) const = 0;
};
Poly* make_poly();
""",
        )
        tc.write_text(
            tmp / "poly.cc",
            r"""#include "poly.h"
extern "C" int64_t cold_vtable_impl(int64_t x);

struct PolyImpl final : Poly {
  int64_t hot_call(int64_t x) const override { return x + 11; }
  int64_t cold_call(int64_t x) const override { return cold_vtable_impl(x); }
};

Poly* make_poly() { return new PolyImpl(); }
""",
        )

        # 3. SysV ABI torture module: 6 int regs + 8 xmm regs + 4 stack args + struct return + varargs (%al) + C++ throw!
        tc.write_text(
            tmp / "lazy_abi.cc",
            r"""
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <stdexcept>

struct PairRet {
  int64_t isum;
  double dsum;
};

extern "C" PairRet lazy_full_abi(
    int64_t i1, int64_t i2, int64_t i3, int64_t i4, int64_t i5, int64_t i6,
    int64_t s7, int64_t s8, int64_t s9, int64_t s10,
    double d1, double d2, double d3, double d4,
    double d5, double d6, double d7, double d8,
    double sd9) {
  int64_t is = i1 * 1 + i2 * 2 + i3 * 3 + i4 * 4 + i5 * 5 + i6 * 6 +
               s7 * 7 + s8 * 8 + s9 * 9 + s10 * 10;
  double ds = d1 + d2 * 2.0 + d3 * 3.0 + d4 * 4.0 +
              d5 * 5.0 + d6 * 6.0 + d7 * 7.0 + d8 * 8.0 + sd9 * 9.0;
  return {is, ds};
}

extern "C" double lazy_varargs_xmm(int pairs, ...) {
  va_list ap;
  va_start(ap, pairs);
  double total = 0.0;
  for (int i = 0; i < pairs; ++i) {
    int iv = va_arg(ap, int);
    double dv = va_arg(ap, double);
    total += static_cast<double>(iv) + dv * 10.0;
  }
  va_end(ap);
  return total;
}

extern "C" void lazy_throw_first_call(int code) {
  throw std::runtime_error("lazy_eh_" + std::to_string(code));
}
""",
        )

        # 4. 32-thread simultaneous first-call race module (compiled with -fvisibility=hidden just like Chrome!)
        tc.write_text(
            tmp / "race_mod.cc",
            r"""
#include <cstdint>
extern "C" int64_t race_first_call(int64_t tid, double scale) {
  return tid * 1000 + static_cast<int64_t>(scale * 10.0) + 42;
}
""",
        )

        # 5. Main driver coordinating phase 1 (before cold_call), phase 2 (after cold_call),
        #    full SysV ABI + varargs + EH + 32-thread first-call storm!
        tc.write_text(
            tmp / "main.cc",
            r"""#include "poly.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

struct PairRet {
  int64_t isum;
  double dsum;
};

extern "C" PairRet lazy_full_abi(
    int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
    int64_t, int64_t, int64_t, int64_t,
    double, double, double, double, double, double, double, double, double);
extern "C" double lazy_varargs_xmm(int pairs, ...);
extern "C" void lazy_throw_first_call(int code);
extern "C" int64_t race_first_call(int64_t tid, double scale);

static std::atomic<bool> g_trigger_phase2{false};
static void on_usr1(int) { g_trigger_phase2.store(true, std::memory_order_release); }

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  std::string phase1_file = argv[1];
  std::string final_file = argv[2];
  std::signal(SIGUSR1, on_usr1);

  std::unique_ptr<Poly> p(make_poly());
  int64_t hot_res = p->hot_call(5);  // 16 — MUST NOT materialize cold_mod.o!

  // 1. Full SysV ABI first-call test (6 int regs + 4 stack ints + 8 xmm regs + 1 stack double)
  PairRet pr = lazy_full_abi(
      1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
      1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, 8.0, 9.0);
  // isum = 1+4+9+16+25+36+49+64+81+100 = 385
  // dsum = 1+4+9+16+25+36+49+64+81 = 285.0

  // 2. Variadic XMM first-call test (%al preservation!)
  double va_res = lazy_varargs_xmm(4, 1, 1.5, 2, 2.5, 3, 3.5, 4, 4.5);
  // (1+15)+(2+25)+(3+35)+(4+45) = 130.0

  // 3. C++ exception thrown on very first lazy call!
  std::string eh_msg;
  try {
    lazy_throw_first_call(909);
  } catch (const std::runtime_error& e) {
    eh_msg = e.what();
  }

  // 4. 32-thread simultaneous first-call race on `race_first_call`!
  constexpr int kThreads = 32;
  std::atomic<int> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> race_errors{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      int64_t r = race_first_call(t, 2.5);
      int64_t exp = static_cast<int64_t>(t) * 1000 + 25 + 42;
      if (r != exp) race_errors.fetch_add(1, std::memory_order_relaxed);
    });
  }
  while (ready.load(std::memory_order_acquire) < kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();

  // Signal Phase 1 ready (cold_mod.o STILL NOT CALLED!)
  {
    std::ofstream ofs(phase1_file);
    ofs << "{\"hot\":" << hot_res
        << ",\"isum\":" << pr.isum
        << ",\"dsum\":" << static_cast<int64_t>(std::llround(pr.dsum))
        << ",\"va\":" << static_cast<int64_t>(std::llround(va_res))
        << ",\"eh\":\"" << eh_msg << "\""
        << ",\"race_errors\":" << race_errors.load() << "}\n";
  }

  // Wait for driver SIGUSR1 after inspecting loaded modules
  while (!g_trigger_phase2.load(std::memory_order_acquire)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }

  // Phase 2: NOW invoke cold_call() on demand!
  int64_t cold_res = p->cold_call(4);  // 477
  {
    std::ofstream ofs(final_file);
    ofs << "{\"cold\":" << cold_res << "}\n";
  }

  bool ok = (hot_res == 16 && pr.isum == 385 &&
             std::fabs(pr.dsum - 285.0) < 1e-6 &&
             std::fabs(va_res - 130.0) < 1e-6 &&
             eh_msg == "lazy_eh_909" &&
             race_errors.load() == 0 &&
             cold_res == 477);
  return ok ? 0 : 1;
}
""",
        )

        cold_o = tc.compile_cxx_bitcode(tmp / "cold_mod.cc", tmp / "cold_mod.o")
        poly_o = tc.compile_cxx_bitcode(tmp / "poly.cc", tmp / "poly.o", extra_flags=[f"-I{tmp}"])
        abi_o = tc.compile_cxx_bitcode(tmp / "lazy_abi.cc", tmp / "lazy_abi.o", exceptions=True, rtti=True)
        race_o = tc.compile_cxx_bitcode(
            tmp / "race_mod.cc", tmp / "race_mod.o", extra_flags=["-fvisibility=hidden"]
        )
        main_o = tc.compile_cxx_bitcode(
            tmp / "main.cc", tmp / "main.o", exceptions=True, rtti=True, extra_flags=[f"-I{tmp}"]
        )

        manifest = tmp / "lazy.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(poly_o), str(cold_o), str(abi_o), str(race_o),
            "-lstdc++", "-lpthread",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m1-lazy-stubs")
        p1_file = tmp / "phase1.json"
        fin_file = tmp / "final.json"
        merged_env = os.environ.copy()
        merged_env.update(env)

        proc = subprocess.Popen(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest), "--", str(p1_file), str(fin_file)],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1, timeout=15.0)
        pid = procs[0]["pid"]

        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline and not p1_file.exists():
            if proc.poll() is not None:
                out, err = proc.communicate()
                raise AssertionError(f"Lazy stub test crashed in phase 1 (rc={proc.returncode}):\n{out}\n{err}")
            time.sleep(0.05)
        assert p1_file.exists(), "Timed out waiting for phase1.json"
        p1 = json.loads(p1_file.read_text())
        print(f"Phase 1 ABI/varargs/EH/32-thread race results: {p1}")
        assert p1 == {
            "hot": 16,
            "isum": 385,
            "dsum": 285,
            "va": 130,
            "eh": "lazy_eh_909",
            "race_errors": 0,
        }, f"Phase 1 mismatch: {p1}"

        # CRITICAL NON-MATERIALIZATION CHECK: cold_mod.o MUST NOT be materialized yet!
        mods_out = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env).stdout
        print(f"Loaded modules BEFORE cold_call: {mods_out.strip()[:300]}")
        assert "cold_mod.o" not in mods_out, (
            f"True lazy stubs violated: cold_mod.o was eagerly materialized before first call!\n{mods_out}"
        )

        # Trigger Phase 2 -> calls cold_call() on demand!
        proc.send_signal(signal.SIGUSR1)
        out, err = proc.communicate(timeout=15)
        if proc.returncode != 0:
            raise AssertionError(f"Process failed rc={proc.returncode}\nstdout={out}\nstderr={err}")
        fin = json.loads(fin_file.read_text())
        assert fin == {"cold": 477}, f"Unexpected cold_call result: {fin}"

        print("PASS: m1_lazy_stubs_stress (true lazy non-materialization, SysV 6-int+8-xmm+stack+varargs %al+EH+32-thread first-call race OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
