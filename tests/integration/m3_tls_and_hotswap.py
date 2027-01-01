#!/usr/bin/env python3
"""M3 Exit Gate: thread_local destructors + newly introduced thread_local via live hotswap on running threads."""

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
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_tls_"))
    proc = None
    try:
        # Part 1 + Part 2 combined in one live multi-threaded binary:
        # - First spawns 16 short-lived threads testing non-trivial thread_local ctor/dtor (expects 16 dtors).
        # - Then keeps 8 long-lived threads running and calling `tls_worker_step(tid)`.
        # - v1 only uses `tls_v1_counter`.
        # - v2 (hotswapped LIVE while those 8 threads are ALREADY running!) introduces a BRAND NEW
        #   `thread_local int g_new_hot_tls` AND a brand new `thread_local HotTlsGuard` with destructor!
        tc.write_text(
            tmp / "tls_mod.h",
            r"""#pragma once
#include <atomic>
#include <cstdint>

extern std::atomic<int> g_short_dtors;
extern std::atomic<int> g_hot_tls_dtors;

struct TlsStepResult {
  int version;
  int old_val;
  int new_val;
};

TlsStepResult tls_worker_step(int tid);
void run_short_tls_check(int tid);
""",
        )

        tc.write_text(
            tmp / "tls_mod_v1.cc",
            r"""#include "tls_mod.h"

struct ShortTlsObj {
  int val;
  ShortTlsObj() : val(10) {}
  ~ShortTlsObj() { g_short_dtors.fetch_add(1, std::memory_order_acq_rel); }
};

static thread_local int g_old_tls = 0;

void run_short_tls_check(int tid) {
  thread_local ShortTlsObj obj;
  obj.val += tid;
}

TlsStepResult tls_worker_step(int tid) {
  g_old_tls += (tid + 1);
  return {1, g_old_tls, 0};
}
""",
        )

        # v2 introduces TWO brand new thread_local variables (POD + non-trivial destructor)!
        tc.write_text(
            tmp / "tls_mod_v2.cc",
            r"""#include "tls_mod.h"

struct ShortTlsObj {
  int val;
  ShortTlsObj() : val(10) {}
  ~ShortTlsObj() { g_short_dtors.fetch_add(1, std::memory_order_acq_rel); }
};

struct HotTlsGuard {
  int tag;
  HotTlsGuard() : tag(100) {}
  ~HotTlsGuard() { g_hot_tls_dtors.fetch_add(1, std::memory_order_acq_rel); }
};

static thread_local int g_old_tls = 0;
static thread_local int g_brand_new_tls = 1000;

void run_short_tls_check(int tid) {
  thread_local ShortTlsObj obj;
  obj.val += tid;
}

TlsStepResult tls_worker_step(int tid) {
  thread_local HotTlsGuard hot_guard;
  g_old_tls += (tid + 1);
  g_brand_new_tls += (tid + 10);
  hot_guard.tag += 1;
  return {2, g_old_tls, g_brand_new_tls};
}
""",
        )

        tc.write_text(
            tmp / "main.cc",
            r"""#include "tls_mod.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

std::atomic<int> g_short_dtors{0};
std::atomic<int> g_hot_tls_dtors{0};

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true, std::memory_order_release); }

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  std::string status_file = argv[1];
  std::string final_file = argv[2];
  std::signal(SIGTERM, on_sig);

  // Phase 1: 16 short-lived threads verifying thread_local destructors run on thread exit
  {
    std::vector<std::thread> short_threads;
    for (int i = 0; i < 16; ++i) {
      short_threads.emplace_back([i]() { run_short_tls_check(i); });
    }
    for (auto& t : short_threads) t.join();
  }

  // Phase 2: 8 ALREADY-RUNNING threads that stay alive across hotswap of new thread_local!
  constexpr int kLong = 8;
  std::atomic<int> saw_v1[kLong]{};
  std::atomic<int> saw_v2[kLong]{};
  std::atomic<int> tls_errors{0};

  std::vector<std::thread> workers;
  for (int i = 0; i < kLong; ++i) {
    workers.emplace_back([&, i]() {
      int expected_new = 1000;
      while (!g_stop.load(std::memory_order_acquire)) {
        auto r = tls_worker_step(i);
        if (r.version == 1) {
          saw_v1[i].fetch_add(1, std::memory_order_relaxed);
        } else if (r.version == 2) {
          expected_new += (i + 10);
          if (r.new_val != expected_new) {
            tls_errors.fetch_add(1, std::memory_order_relaxed);
          }
          saw_v2[i].fetch_add(1, std::memory_order_relaxed);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    });
  }

  std::string tmp_s = status_file + ".tmp";
  while (!g_stop.load(std::memory_order_acquire)) {
    int v1_ready = 0, v2_ready = 0;
    for (int i = 0; i < kLong; ++i) {
      if (saw_v1[i].load() >= 5) ++v1_ready;
      if (saw_v2[i].load() >= 5) ++v2_ready;
    }
    std::ofstream ofs(tmp_s);
    ofs << "{\"short_dtors\":" << g_short_dtors.load()
        << ",\"v1_threads\":" << v1_ready
        << ",\"v2_threads\":" << v2_ready
        << ",\"tls_errors\":" << tls_errors.load() << "}\n";
    ofs.close();
    std::rename(tmp_s.c_str(), status_file.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }

  for (auto& t : workers) t.join();

  // After all 8 long threads join, their newly hotswapped thread_local destructors MUST have run!
  std::ofstream fofs(final_file);
  fofs << "{\"short_dtors\":" << g_short_dtors.load()
       << ",\"hot_tls_dtors\":" << g_hot_tls_dtors.load()
       << ",\"tls_errors\":" << tls_errors.load() << "}\n";
  fofs.close();
  return (g_short_dtors.load() == 16 && g_hot_tls_dtors.load() == kLong && tls_errors.load() == 0) ? 0 : 1;
}
""",
        )

        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o", extra_flags=[f"-I{tmp}"])
        v1_o = tc.compile_cxx_bitcode(tmp / "tls_mod_v1.cc", tmp / "tls_mod_v1.o", extra_flags=[f"-I{tmp}"])
        v2_o = tc.compile_cxx_bitcode(tmp / "tls_mod_v2.cc", tmp / "tls_mod_v2.o", extra_flags=[f"-I{tmp}"])

        manifest = tmp / "tls_test.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o), str(v1_o),
            "-lstdc++", "-lpthread",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m3-tls")
        status_file = tmp / "status.json"
        final_file = tmp / "final.json"
        merged_env = os.environ.copy()
        merged_env.update(env)
        proc = subprocess.Popen(
            [
                str(bins.llvmvm), "run", "--tier=1", "--no-cache",
                str(manifest), "--", str(status_file), str(final_file),
            ],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1)
        pid = procs[0]["pid"]

        # Wait until Phase 1 dtors == 16 and all 8 running threads have executed v1
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if status_file.exists():
                st = json.loads(status_file.read_text())
                if st["short_dtors"] == 16 and st["v1_threads"] == 8:
                    break
            time.sleep(0.05)
        st1 = json.loads(status_file.read_text())
        print(f"Pre-swap TLS status: {st1}")
        assert st1["short_dtors"] == 16
        assert st1["v1_threads"] == 8

        # Live hotswap v2 introducing NEW thread_local variables on ALREADY-RUNNING threads!
        mod_out = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env).stdout
        mod_id = "tls_mod_v1.o#0"
        mods = tc.parse_json_from_output(mod_out)
        if isinstance(mods, list):
            for m in mods:
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "tls_mod_v1" in mid:
                    mod_id = mid
                    break
        tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", mod_id, str(v2_o)],
            env=env,
        )

        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            st = json.loads(status_file.read_text())
            if st["v2_threads"] == 8:
                break
            time.sleep(0.05)
        st2 = json.loads(status_file.read_text())
        print(f"Post-swap TLS status: {st2}")
        assert st2["v2_threads"] == 8
        assert st2["tls_errors"] == 0, f"Cross-thread TLS corruption on hotswapped thread_local! {st2}"

        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=15)
        assert final_file.exists(), f"Missing final TLS report! rc={proc.returncode} err={err}"
        fin = json.loads(final_file.read_text())
        print(f"Final TLS report: {fin}")
        assert fin["short_dtors"] == 16
        assert fin["hot_tls_dtors"] == 8, f"Newly hotswapped thread_local destructors failed to run: {fin}"
        assert fin["tls_errors"] == 0
        assert proc.returncode == 0
        print("PASS: m3_tls_and_hotswap (thread_local destructors + newly hotswapped thread_local on running threads OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
