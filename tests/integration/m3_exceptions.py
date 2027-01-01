#!/usr/bin/env python3
"""M3 Exit Gate: C++ exceptions (.eh_frame) & RTTI across JIT<->JIT and JIT<->host .so boundaries."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_exceptions_"))
    try:
        # Native shared library compiled normally (host ELF with real .eh_frame!)
        tc.write_text(
            tmp / "host_bridge.cc",
            r"""
#include <stdexcept>
#include <string>

extern "C" void host_call_through(void (*cb)(int), int v) {
  cb(v);
}

extern "C" void host_throw_runtime(int code) {
  throw std::runtime_error("from_host_so:" + std::to_string(code));
}

extern "C" int host_catch_from_jit(void (*cb)()) {
  try {
    cb();
    return 0;
  } catch (const std::runtime_error& e) {
    return std::string(e.what()) == "jit_to_host_err" ? 777 : -1;
  } catch (...) {
    return -2;
  }
}
""",
        )

        # Guest TU 1: custom exception + RAII guard + thrower
        tc.write_text(
            tmp / "thrower.h",
            r"""#pragma once
#include <stdexcept>
#include <string>

struct CustomError : std::runtime_error {
  int code;
  CustomError(int c, const std::string& msg) : std::runtime_error(msg), code(c) {}
};

struct RttiBase { virtual ~RttiBase() = default; };
struct RttiDerived : RttiBase { int tag = 4242; };

void jit_throw_with_raii(int code, std::string* trace);
RttiBase* make_rtti_derived();
extern "C" void jit_throw_for_host();
extern "C" void jit_cb_throw(int v);
""",
        )
        tc.write_text(
            tmp / "thrower.cc",
            r"""#include "thrower.h"

struct ScopeLog {
  std::string* log;
  const char* name;
  ScopeLog(std::string* l, const char* n) : log(l), name(n) {}
  ~ScopeLog() {
    if (log) {
      *log += name;
      *log += ";";
    }
  }
};

static void inner_throw(int code, std::string* trace) {
  ScopeLog g(trace, "inner");
  throw CustomError(code, "jit_inner_boom");
}

void jit_throw_with_raii(int code, std::string* trace) {
  ScopeLog g(trace, "outer");
  inner_throw(code, trace);
}

RttiBase* make_rtti_derived() {
  return new RttiDerived();
}

extern "C" void jit_throw_for_host() {
  throw std::runtime_error("jit_to_host_err");
}

extern "C" void jit_cb_throw(int v) {
  throw CustomError(v, "jit_through_host_so");
}
""",
        )

        # Guest TU 2: main testing all 4 exception crossing directions + RTTI dynamic_cast
        tc.write_text(
            tmp / "main.cc",
            r"""#include "thrower.h"
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>

extern "C" void host_call_through(void (*cb)(int), int v);
extern "C" void host_throw_runtime(int code);
extern "C" int host_catch_from_jit(void (*cb)());

int main() {
  // 1. JIT TU A throws -> caught in JIT TU B with RAII unwind order check
  std::string unwind_log;
  int c1 = 0;
  try {
    jit_throw_with_raii(101, &unwind_log);
  } catch (const CustomError& e) {
    c1 = e.code;
  }

  // 2. JIT -> Native .so -> JIT callback throws -> caught in outer JIT!
  int c2 = 0;
  std::string m2;
  try {
    host_call_through(&jit_cb_throw, 202);
  } catch (const CustomError& e) {
    c2 = e.code;
    m2 = e.what();
  }

  // 3. Native .so throws std::runtime_error -> caught in JIT!
  std::string m3;
  try {
    host_throw_runtime(303);
  } catch (const std::runtime_error& e) {
    m3 = e.what();
  }

  // 4. JIT throws -> caught inside Native .so!
  int c4 = host_catch_from_jit(&jit_throw_for_host);

  // 5. Cross-TU RTTI dynamic_cast
  std::unique_ptr<RttiBase> obj(make_rtti_derived());
  auto* der = dynamic_cast<RttiDerived*>(obj.get());
  int rtti_tag = der ? der->tag : -1;

  std::printf("c1=%d unwind=%s c2=%d m2=%s m3=%s c4=%d rtti=%d\n",
              c1, unwind_log.c_str(), c2, m2.c_str(), m3.c_str(), c4, rtti_tag);
  if (c1 != 101 || unwind_log != "inner;outer;" || c2 != 202 ||
      m2 != "jit_through_host_so" || m3 != "from_host_so:303" ||
      c4 != 777 || rtti_tag != 4242) {
    return 1;
  }
  return 0;
}
""",
        )

        host_so = tc.compile_shared_lib(
            tmp / "host_bridge.cc",
            tmp / "libhost_bridge.so",
            cpp=True,
            exceptions=True,
        )
        thrower_o = tc.compile_cxx_bitcode(
            tmp / "thrower.cc", tmp / "thrower.o", exceptions=True, rtti=True, extra_flags=[f"-I{tmp}"]
        )
        main_o = tc.compile_cxx_bitcode(
            tmp / "main.cc", tmp / "main.o", exceptions=True, rtti=True, extra_flags=[f"-I{tmp}"]
        )

        manifest = tmp / "exceptions.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(thrower_o),
            str(host_so),
            "-lstdc++",
        ])

        _, _, env = tc.make_session_env(tmp, session_id="m3-exceptions")
        res = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest)],
            env=env,
        )
        print(f"Exceptions stdout: {res.stdout.strip()}")
        assert "c1=101 unwind=inner;outer; c2=202 m2=jit_through_host_so m3=from_host_so:303 c4=777 rtti=4242" in res.stdout
        print("PASS: m3_exceptions (JIT<->JIT & JIT<->host .so C++ exceptions + RTTI verified)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
