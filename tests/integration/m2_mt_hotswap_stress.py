#!/usr/bin/env python3
"""M2 Exit Gate: 32-thread live C++23 server stress test for hotswap + state preservation + rollback."""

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


def read_status(status_path: Path) -> dict | None:
    if not status_path.exists():
        return None
    try:
        return json.loads(status_path.read_text(encoding="utf-8"))
    except Exception:
        return None


def wait_status(status_path: Path, pred, desc: str, timeout: float = 20.0) -> dict:
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        st = read_status(status_path)
        if st is not None:
            last = st
            if pred(st):
                return st
        time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for {desc}; last status={last}")


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_mt_hotswap_"))
    proc = None
    try:
        tc.write_text(
            tmp / "logic.h",
            r"""#pragma once
#include <atomic>
#include <cstdint>

struct Handler {
  virtual ~Handler() = default;
  virtual int compute(int x) const = 0;
  virtual const char* banner() const = 0;
};

struct Singleton {
  uint64_t magic;
  std::atomic<uint64_t> hits;
};

Handler* create_handler();
int transform_value(int x);
using CallbackFn = int (*)(int);
CallbackFn get_local_callback();
Singleton& get_singleton();
uint64_t get_singleton_init_count();
uint64_t get_request_count();
void record_request();
uint64_t get_secret_token();
""",
        )

        logic_template = r"""#include "logic.h"
#include <atomic>
#include <cstdint>

static std::atomic<uint64_t> g_requests{0};
static uint64_t g_secret_token = 0xCAFEBABE12345678ULL;
static std::atomic<uint64_t> g_singleton_inits{0};

// Address-taken local (static) callback: MUST get canonical <mod>::local_cb trampoline!
static int local_cb(int x) {
  return x * __CB_MUL__ + __CB_ADD__;
}

CallbackFn get_local_callback() {
  return &local_cb;
}

Singleton& get_singleton() {
  static Singleton instance = []() {
    g_singleton_inits.fetch_add(1, std::memory_order_acq_rel);
    return Singleton{0x5161E701ULL, 0};
  }();
  instance.hits.fetch_add(1, std::memory_order_relaxed);
  return instance;
}

uint64_t get_singleton_init_count() {
  return g_singleton_inits.load(std::memory_order_acquire);
}

uint64_t get_request_count() {
  return g_requests.load(std::memory_order_acquire);
}

void record_request() {
  g_requests.fetch_add(1, std::memory_order_relaxed);
}

uint64_t get_secret_token() {
  return g_secret_token;
}

int transform_value(int x) {
  return x * __FN_MUL__ + __FN_ADD__;
}

struct LiveHandler final : Handler {
  int compute(int x) const override {
    return x + __VIRT_ADD__;
  }
  const char* banner() const override {
    return "__BANNER__";
  }
};

Handler* create_handler() {
  return new LiveHandler();
}
"""

        v1_src = (
            logic_template.replace("__CB_MUL__", "2")
            .replace("__CB_ADD__", "1")
            .replace("__FN_MUL__", "3")
            .replace("__FN_ADD__", "10")
            .replace("__VIRT_ADD__", "100")
            .replace("__BANNER__", "BANNER_V1")
        )
        v2_src = (
            logic_template.replace("__CB_MUL__", "5")
            .replace("__CB_ADD__", "7")
            .replace("__FN_MUL__", "11")
            .replace("__FN_ADD__", "20")
            .replace("__VIRT_ADD__", "200")
            .replace("__BANNER__", "BANNER_V2_HOTSWAPPED")
        )

        # IMPORTANT: Compile v1 and v2 with the SAME source filename (`logic.cc`) in separate dirs
        # OR same module path so module provenance/local naming matches seamlessly.
        (tmp / "v1").mkdir()
        (tmp / "v2").mkdir()
        tc.write_text(tmp / "v1/logic.cc", v1_src)
        tc.write_text(tmp / "v2/logic.cc", v2_src)

        tc.write_text(
            tmp / "server_main.cc",
            r"""#include "logic.h"
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

static std::atomic<bool> g_stop{false};

static void on_sigterm(int) {
  g_stop.store(true, std::memory_order_release);
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  const std::string status_path = argv[1];
  const std::string tmp_path = status_path + ".tmp";

  std::signal(SIGTERM, on_sigterm);
  std::signal(SIGINT, on_sigterm);

  // Capture ALL addresses BEFORE threads start & BEFORE hotswap!
  Handler* h = create_handler();
  void* initial_vptr = *reinterpret_cast<void**>(h);
  int (*captured_fn)(int) = &transform_value;
  CallbackFn captured_local_cb = get_local_callback();
  Singleton* initial_singleton = &get_singleton();

  std::atomic<uint64_t> bad_results{0};
  std::atomic<uint64_t> pointer_mismatches{0};
  std::atomic<uint64_t> v1_obs{0};
  std::atomic<uint64_t> v2_obs{0};

  constexpr int kThreads = 32;
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      while (!g_stop.load(std::memory_order_acquire)) {
        record_request();
        int v_res = h->compute(10);
        int f_res = captured_fn(10);
        int c_res = captured_local_cb(10);
        const char* b = h->banner();
        Singleton& s = get_singleton();

        // Check pointer invariance
        if (*reinterpret_cast<void**>(h) != initial_vptr ||
            &s != initial_singleton ||
            reinterpret_cast<void*>(&transform_value) != reinterpret_cast<void*>(captured_fn) ||
            reinterpret_cast<void*>(get_local_callback()) != reinterpret_cast<void*>(captured_local_cb)) {
          pointer_mismatches.fetch_add(1, std::memory_order_relaxed);
        }

        // Each individual call must return either exact v1 or exact v2 (never garbage!)
        bool ok_v = (v_res == 110 || v_res == 210);
        bool ok_f = (f_res == 40 || f_res == 130);
        bool ok_c = (c_res == 21 || c_res == 57);
        bool ok_b = (std::strcmp(b, "BANNER_V1") == 0 ||
                     std::strcmp(b, "BANNER_V2_HOTSWAPPED") == 0);
        if (!ok_v || !ok_f || !ok_c || !ok_b || get_secret_token() != 0xCAFEBABE12345678ULL) {
          bad_results.fetch_add(1, std::memory_order_relaxed);
        }
        if (v_res == 110 && f_res == 40 && c_res == 21 && std::strcmp(b, "BANNER_V1") == 0) {
          v1_obs.fetch_add(1, std::memory_order_relaxed);
        } else if (v_res == 210 && f_res == 130 && c_res == 57 &&
                   std::strcmp(b, "BANNER_V2_HOTSWAPPED") == 0) {
          v2_obs.fetch_add(1, std::memory_order_relaxed);
        }
        if ((t & 7) == 0) {
          std::this_thread::yield();
        }
      }
    });
  }

  // Publish live JSON snapshot every 30ms
  while (!g_stop.load(std::memory_order_acquire)) {
    int cur_v = h->compute(10);
    int cur_f = captured_fn(10);
    int cur_c = captured_local_cb(10);
    const char* cur_b = h->banner();
    std::ofstream ofs(tmp_path);
    ofs << "{"
        << "\"requests\":" << get_request_count() << ","
        << "\"singleton_inits\":" << get_singleton_init_count() << ","
        << "\"singleton_hits\":" << initial_singleton->hits.load(std::memory_order_relaxed) << ","
        << "\"secret_ok\":" << (get_secret_token() == 0xCAFEBABE12345678ULL ? "true" : "false") << ","
        << "\"bad_results\":" << bad_results.load(std::memory_order_relaxed) << ","
        << "\"pointer_mismatches\":" << pointer_mismatches.load(std::memory_order_relaxed) << ","
        << "\"v1_obs\":" << v1_obs.load(std::memory_order_relaxed) << ","
        << "\"v2_obs\":" << v2_obs.load(std::memory_order_relaxed) << ","
        << "\"cur_virt\":" << cur_v << ","
        << "\"cur_fn\":" << cur_f << ","
        << "\"cur_cb\":" << cur_c << ","
        << "\"cur_banner\":\"" << cur_b << "\","
        << "\"vptr\":" << reinterpret_cast<uintptr_t>(*reinterpret_cast<void**>(h)) << ","
        << "\"fn_ptr\":" << reinterpret_cast<uintptr_t>(captured_fn) << ","
        << "\"cb_ptr\":" << reinterpret_cast<uintptr_t>(captured_local_cb) << ","
        << "\"singleton_ptr\":" << reinterpret_cast<uintptr_t>(initial_singleton)
        << "}\n";
    ofs.close();
    std::rename(tmp_path.c_str(), status_path.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }

  for (auto& th : workers) th.join();
  delete h;
  return (bad_results.load() == 0 && pointer_mismatches.load() == 0) ? 0 : 1;
}
""",
        )

        # Compile v1, v2, and server_main with Chromium Clang 23 LTO flags + -I tmp
        logic_v1_o = tc.compile_cxx_bitcode(
            tmp / "v1/logic.cc", tmp / "logic_v1.o", extra_flags=[f"-I{tmp}"]
        )
        logic_v2_o = tc.compile_cxx_bitcode(
            tmp / "v2/logic.cc", tmp / "logic_v2.o", extra_flags=[f"-I{tmp}"]
        )
        main_o = tc.compile_cxx_bitcode(
            tmp / "server_main.cc", tmp / "server_main.o", extra_flags=[f"-I{tmp}"]
        )

        manifest = tmp / "server.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(logic_v1_o),
            "-lstdc++",
            "-lpthread",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-mt-stress")
        status_path = tmp / "status.json"
        merged_env = os.environ.copy()
        merged_env.update(env)

        proc = subprocess.Popen(
            [
                str(bins.llvmvm),
                "run",
                "--tier=1",
                "--no-cache",
                str(manifest),
                "--",
                str(status_path),
            ],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        # 1. Wait for ControlServer registration & 32 threads hammering v1
        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1, timeout=20.0)
        pid = procs[0]["pid"]
        print(f"Live 32-thread server registered: pid={pid}")

        ps_out = tc.run_cmd([str(bins.llvmvm_ctl), "ps", "--session", sid], env=env).stdout
        assert str(pid) in ps_out, f"llvmvm-ctl ps did not list pid {pid}:\n{ps_out}"

        st_v1 = wait_status(
            status_path,
            lambda s: s["requests"] >= 50000 and s["cur_banner"] == "BANNER_V1",
            "50k v1 requests",
        )
        print(f"Pre-swap status: requests={st_v1['requests']} v1_obs={st_v1['v1_obs']} banner={st_v1['cur_banner']}")
        assert st_v1["bad_results"] == 0
        assert st_v1["pointer_mismatches"] == 0
        assert st_v1["singleton_inits"] == 1
        assert st_v1["secret_ok"] is True

        # Inspect loaded modules via llvmvm-ctl inspect
        mod_out = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env).stdout
        mods_json = tc.parse_json_from_output(mod_out)
        logic_mod_id = None
        if isinstance(mods_json, list):
            for m in mods_json:
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "logic_v1.o" in mid or "logic.cc" in str(m):
                    logic_mod_id = mid
                    break
        elif isinstance(mods_json, dict):
            for m in mods_json.get("modules", []):
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "logic_v1.o" in mid or "logic.cc" in str(m):
                    logic_mod_id = mid
                    break

        # 2. LIVE HOTSWAP under 32 concurrent hammering threads!
        swap_cmd = [str(bins.llvmvm_ctl), "swap", "--pid", str(pid)]
        if logic_mod_id:
            swap_cmd.extend(["--module", logic_mod_id])
        swap_cmd.append(str(logic_v2_o))
        swap_res = tc.run_cmd(swap_cmd, env=env)
        print(f"Swap output: {swap_res.stdout.strip()}")

        st_v2 = wait_status(
            status_path,
            lambda s: s["cur_banner"] == "BANNER_V2_HOTSWAPPED" and s["v2_obs"] >= 20000,
            "v2 hotswap active on 32 threads",
        )
        print(f"Post-swap status: requests={st_v2['requests']} v2_obs={st_v2['v2_obs']} banner={st_v2['cur_banner']}")

        # Verify ALL M2 Exit Gate invariants!
        assert st_v2["bad_results"] == 0, f"Detected corrupted results during live swap: {st_v2}"
        assert st_v2["pointer_mismatches"] == 0, f"Pointer identity broke during swap: {st_v2}"
        assert st_v2["secret_ok"] is True, "Mutable global g_secret_token corrupted!"
        assert st_v2["singleton_inits"] == 1, f"Static local singleton re-initialized! {st_v2}"
        assert st_v2["requests"] > st_v1["requests"], "Global request counter reset!"
        assert st_v2["vptr"] == st_v1["vptr"], "Vtable pointer changed!"
        assert st_v2["fn_ptr"] == st_v1["fn_ptr"], "Function pointer changed!"
        assert st_v2["cb_ptr"] == st_v1["cb_ptr"], "Address-taken static callback pointer changed!"
        assert st_v2["singleton_ptr"] == st_v1["singleton_ptr"], "Singleton address changed!"
        assert st_v2["cur_virt"] == 210
        assert st_v2["cur_fn"] == 130
        assert st_v2["cur_cb"] == 57

        # 3. LIVE O(1) ROLLBACK back to v1!
        rb_target = logic_mod_id or "logic_v1.o#0"
        rb_res = tc.run_cmd([str(bins.llvmvm_ctl), "rollback", "--pid", str(pid), rb_target], env=env)
        print(f"Rollback output: {rb_res.stdout.strip()}")

        st_rb = wait_status(
            status_path,
            lambda s: s["cur_banner"] == "BANNER_V1" and s["cur_virt"] == 110,
            "rollback back to v1",
        )
        print(f"Post-rollback status: requests={st_rb['requests']} banner={st_rb['cur_banner']}")
        assert st_rb["bad_results"] == 0
        assert st_rb["pointer_mismatches"] == 0
        assert st_rb["singleton_inits"] == 1
        assert st_rb["requests"] > st_v2["requests"]
        assert st_rb["vptr"] == st_v1["vptr"]
        assert st_rb["fn_ptr"] == st_v1["fn_ptr"]
        assert st_rb["cur_fn"] == 40
        assert st_rb["cur_cb"] == 21

        # Clean shutdown
        proc.send_signal(signal.SIGTERM)
        out, err = proc.communicate(timeout=15)
        if proc.returncode != 0:
            raise AssertionError(f"Server exited rc={proc.returncode}\nstdout={out}\nstderr={err}")
        print("PASS: m2_mt_hotswap_stress (32 threads, 0 crashes, state+pointers preserved, swap+rollback OK)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
