#!/usr/bin/env python3
"""M2 Exit Gate: ABI-breaking struct layout, signature, global size, and vtable edits rejected cleanly with JSON diffs."""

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
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m2_abi_reject_"))
    proc = None
    try:
        # Base v1 module (compiled with -g so DWARF DICompositeType schemas are full!)
        base_v1 = r"""
#include <cstdint>

struct Payload {
  int32_t a;
  double b;
};

struct Service {
  virtual ~Service() = default;
  virtual int f1(int x) const { return x + 1; }
  virtual int f2(int x) const { return x + 2; }
};

int g_table[4] = {10, 20, 30, 40};

extern "C" int process_payload(Payload* p, int k) {
  return p->a + static_cast<int>(p->b) + k + g_table[0];
}

extern "C" Service* make_service() {
  return new Service();
}
"""
        # Candidate A: Struct layout break (adds field before `b`!)
        bad_struct = base_v1.replace(
            "struct Payload {\n  int32_t a;\n  double b;\n};",
            "struct Payload {\n  int32_t a;\n  int64_t injected_break;\n  double b;\n};",
        )
        # Candidate B: Function signature mismatch (extern "C" same mangled name, different params!)
        bad_sig = base_v1.replace(
            'extern "C" int process_payload(Payload* p, int k) {\n  return p->a + static_cast<int>(p->b) + k + g_table[0];\n}',
            'extern "C" int process_payload(Payload* p, int k, int extra) {\n  return p->a + k + extra;\n}',
        )
        # Candidate C: Mutable global size change (g_table[4] -> g_table[16])
        bad_global = base_v1.replace(
            "int g_table[4] = {10, 20, 30, 40};",
            "int g_table[16] = {10, 20, 30, 40, 50};",
        )
        # Candidate D: Vtable slot layout break (inserts new virtual method f0 before f1!)
        bad_vtable = base_v1.replace(
            "  virtual int f1(int x) const { return x + 1; }",
            "  virtual int f0() const { return 999; }\n  virtual int f1(int x) const { return x + 1; }",
        )
        # Candidate E: Valid compatible v2 edit!
        good_v2 = base_v1.replace(
            "return p->a + static_cast<int>(p->b) + k + g_table[0];",
            "return p->a + static_cast<int>(p->b) + k + g_table[0] + 500;",
        )

        tc.write_text(tmp / "mod_v1.cc", base_v1)
        tc.write_text(tmp / "mod_bad_struct.cc", bad_struct)
        tc.write_text(tmp / "mod_bad_sig.cc", bad_sig)
        tc.write_text(tmp / "mod_bad_global.cc", bad_global)
        tc.write_text(tmp / "mod_bad_vtable.cc", bad_vtable)
        tc.write_text(tmp / "mod_good_v2.cc", good_v2)

        tc.write_text(
            tmp / "main.cc",
            r"""
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

struct Payload {
  int32_t a;
  double b;
};
struct Service {
  virtual ~Service() = default;
  virtual int f1(int x) const;
  virtual int f2(int x) const;
};
extern "C" int process_payload(Payload* p, int k);
extern "C" Service* make_service();

static std::atomic<bool> g_stop{false};
static void on_sig(int) { g_stop.store(true); }

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  std::string out_file = argv[1];
  std::string tmp_file = out_file + ".tmp";
  std::signal(SIGTERM, on_sig);
  Payload p{5, 7.0};
  Service* svc = make_service();

  while (!g_stop.load()) {
    int r = process_payload(&p, 3);
    int s1 = svc->f1(10);
    int s2 = svc->f2(10);
    std::ofstream ofs(tmp_file);
    ofs << "{\"process\":" << r << ",\"f1\":" << s1 << ",\"f2\":" << s2 << "}\n";
    ofs.close();
    std::rename(tmp_file.c_str(), out_file.c_str());
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
  }
  delete svc;
  return 0;
}
""",
        )

        # Compile with -g2 so DWARF DICompositeType fields are richly preserved!
        g2 = ["-g2"]
        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o", extra_flags=g2)
        v1_o = tc.compile_cxx_bitcode(tmp / "mod_v1.cc", tmp / "mod_v1.o", extra_flags=g2)
        bad_objs = {
            "struct_layout": tc.compile_cxx_bitcode(tmp / "mod_bad_struct.cc", tmp / "bad_struct.o", extra_flags=g2),
            "fn_signature": tc.compile_cxx_bitcode(tmp / "mod_bad_sig.cc", tmp / "bad_sig.o", extra_flags=g2),
            "global_layout": tc.compile_cxx_bitcode(tmp / "mod_bad_global.cc", tmp / "bad_global.o", extra_flags=g2),
            "vtable": tc.compile_cxx_bitcode(tmp / "mod_bad_vtable.cc", tmp / "bad_vtable.o", extra_flags=g2),
        }
        good_v2_o = tc.compile_cxx_bitcode(tmp / "mod_good_v2.cc", tmp / "good_v2.o", extra_flags=g2)

        manifest = tmp / "abi_test.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(v1_o),
            "-lstdc++",
        ])

        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m2-abi-reject")
        out_file = tmp / "state.json"
        merged_env = os.environ.copy()
        merged_env.update(env)
        proc = subprocess.Popen(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest), "--", str(out_file)],
            env=merged_env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )

        procs = tc.wait_for_procs(ctrl_dir, sid, min_count=1)
        pid = procs[0]["pid"]
        initial_epoch = procs[0].get("epoch", 0)

        # Wait for v1 baseline: process = 5 + 7 + 3 + 10 = 25, f1=11, f2=12
        deadline = time.monotonic() + 15.0
        while time.monotonic() < deadline:
            if out_file.exists():
                st = json.loads(out_file.read_text())
                if st["process"] == 25:
                    break
            time.sleep(0.05)
        assert json.loads(out_file.read_text()) == {"process": 25, "f1": 11, "f2": 12}

        # Find v1 module_id
        mod_out = tc.run_cmd([str(bins.llvmvm_ctl), "inspect", str(pid), "--modules"], env=env).stdout
        mod_id = "mod_v1.o#0"
        mods = tc.parse_json_from_output(mod_out)
        if isinstance(mods, list):
            for m in mods:
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "mod_v1.o" in mid:
                    mod_id = mid
                    break
        elif isinstance(mods, dict):
            for m in mods.get("modules", []):
                mid = m.get("module_id", "") if isinstance(m, dict) else str(m)
                if "mod_v1.o" in mid:
                    mod_id = mid
                    break

        # Adversarial rejection checks!
        for expected_cat, bad_o in bad_objs.items():
            r = tc.run_cmd(
                [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", mod_id, str(bad_o)],
                env=env,
                check=False,
            )
            combined = r.stdout + "\n" + r.stderr
            print(f"[reject {expected_cat}] rc={r.returncode} out={combined.strip()[:240]}")
            parsed = tc.parse_json_from_output(r.stdout) or tc.parse_json_from_output(r.stderr)
            rejected = (r.returncode != 0) or (isinstance(parsed, dict) and parsed.get("ok") is False)
            assert rejected, f"ABI-breaking candidate '{expected_cat}' was NOT rejected! Output:\n{combined}"
            # Verify structured diagnostics are present
            assert (expected_cat in combined) or (isinstance(parsed, dict) and len(parsed.get("diagnostics", [])) > 0), (
                f"Expected structured diff diagnostic for {expected_cat}, got:\n{combined}"
            )
            # Verify ZERO live mutation & process still alive!
            time.sleep(0.1)
            assert proc.poll() is None, f"Process crashed after rejecting {expected_cat}!"
            cur = json.loads(out_file.read_text())
            assert cur == {"process": 25, "f1": 11, "f2": 12}, f"Live state mutated after rejected {expected_cat}: {cur}"
            cur_procs = tc.find_session_procs(ctrl_dir, sid)
            if cur_procs:
                assert cur_procs[0].get("epoch", 0) == initial_epoch, (
                    f"Epoch mutated after rejected {expected_cat}!"
                )

        # Finally verify a VALID compatible v2 swap STILL succeeds cleanly!
        r_ok = tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", mod_id, str(good_v2_o)],
            env=env,
        )
        print(f"[valid v2 swap] {r_ok.stdout.strip()}")
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            cur = json.loads(out_file.read_text())
            if cur["process"] == 525:
                break
            time.sleep(0.05)
        assert json.loads(out_file.read_text()) == {"process": 525, "f1": 11, "f2": 12}

        proc.send_signal(signal.SIGTERM)
        proc.communicate(timeout=10)
        print("PASS: m2_abi_rejection (all 4 ABI breaks cleanly rejected with diagnostics + zero live mutation)")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
