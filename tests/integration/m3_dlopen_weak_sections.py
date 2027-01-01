#!/usr/bin/env python3
"""M3 Exit Gate: dlopen/dlsym(RTLD_NEXT localtime & RTLD_DEFAULT), weak-undef=0, __start_/__stop_ custom sections, ctors/atexit."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_shims_"))
    try:
        # External plugin .so loaded dynamically via dlopen("$ORIGIN/libplugin_m3.so")
        tc.write_text(
            tmp / "plugin.cc",
            'extern "C" int plugin_magic(int x) { return x * 10 + 7; }\n',
        )

        # Native ELF (.o, non-bitcode) TU with anonymous .init_array.150 and .init_array ctors
        # (no symbols covering the .init_array* blocks — verifies JITLink does not dead-strip them).
        tc.write_text(
            tmp / "native_ctor.cc",
            r"""
extern "C" void record_order(const char* tag);

__attribute__((constructor(150))) static void ctor_native_150() {
  record_order("native150");
}
__attribute__((constructor)) static void ctor_native_def() {
  record_order("nativeDef");
}
""",
        )

        # Second TU contributing to custom ELF section `mysec` + priority 101 ctor
        tc.write_text(
            tmp / "sec_b.cc",
            r"""
#include <cstdio>

struct MySecEntry {
  int id;
  int weight;
};

__attribute__((section("mysec"), used, aligned(8)))
static const MySecEntry kEntryB = {2, 200};

extern "C" void record_order(const char* tag);

__attribute__((constructor(101))) static void ctor_prio_101() {
  record_order("ctor101");
}

extern "C" int sec_b_anchor() { return kEntryB.id; }
""",
        )

        # Main TU testing:
        # 1. Chrome-style localtime() override calling dlsym(RTLD_NEXT, "localtime")!
        # 2. dlsym(RTLD_DEFAULT, "guest_target_fn") and dlopen(NULL, RTLD_LAZY)
        # 3. dlopen("libplugin_m3.so") using $ORIGIN rpath
        # 4. Weak undefined symbol == nullptr
        # 5. Custom section __start_mysec .. __stop_mysec across TWO TUs
        # 6. Priority ctors (101 -> 200 -> default -> main) + LIFO atexit!
        tc.write_text(
            tmp / "main.cc",
            r"""
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <string>

struct MySecEntry {
  int id;
  int weight;
};

__attribute__((section("mysec"), used, aligned(8)))
static const MySecEntry kEntryA = {1, 100};

extern "C" const MySecEntry __start_mysec[];
extern "C" const MySecEntry __stop_mysec[];
extern "C" int sec_b_anchor();

// Weak undefined symbol: MUST resolve to nullptr without link failure!
extern "C" __attribute__((weak)) int nonexistent_weak_hook(int);

static char g_order[256];
extern "C" void record_order(const char* tag) {
  if (g_order[0] != '\0') std::strncat(g_order, ",", sizeof(g_order) - std::strlen(g_order) - 1);
  std::strncat(g_order, tag, sizeof(g_order) - std::strlen(g_order) - 1);
}

__attribute__((constructor(200))) static void ctor_prio_200() {
  record_order("ctor200");
}
__attribute__((constructor)) static void ctor_default() {
  record_order("ctorDef");
}

static void atexit_first() { std::printf("ATEXIT_1\n"); std::fflush(stdout); }
static void atexit_second() { std::printf("ATEXIT_2\n"); std::fflush(stdout); }

static int g_localtime_override_hits = 0;

// Chrome sandbox override pattern (build/linux/chrome.map)!
extern "C" struct tm* localtime(const time_t* timer) {
  ++g_localtime_override_hits;
  using LocaltimeFn = struct tm* (*)(const time_t*);
  static LocaltimeFn real_localtime =
      reinterpret_cast<LocaltimeFn>(dlsym(RTLD_NEXT, "localtime"));
  if (!real_localtime) return nullptr;
  return real_localtime(timer);
}

extern "C" int guest_target_fn(int x) {
  return x * 4 + 3;
}

int main() {
  record_order("main");
  std::atexit(atexit_first);
  std::atexit(atexit_second);

  // 1. Test RTLD_NEXT localtime override
  time_t epoch = 1700000000;
  struct tm* t = localtime(&epoch);
  int year_ok = (t != nullptr && (t->tm_year + 1900) == 2023) ? 1 : 0;

  // 2. Test RTLD_DEFAULT & dlopen(NULL) returning canonical guest symbol
  auto fn_def = reinterpret_cast<int (*)(int)>(dlsym(RTLD_DEFAULT, "guest_target_fn"));
  void* self_h = dlopen(nullptr, RTLD_LAZY);
  auto fn_self = self_h ? reinterpret_cast<int (*)(int)>(dlsym(self_h, "guest_target_fn")) : nullptr;
  int dlsym_val = (fn_def && fn_self && fn_def == fn_self && fn_def == &guest_target_fn)
                      ? fn_def(10)
                      : -1;

  // 3. Test dlopen of external .so via $ORIGIN
  void* plug = dlopen("$ORIGIN/libplugin_m3.so", RTLD_NOW);
  if (!plug) plug = dlopen("libplugin_m3.so", RTLD_NOW);
  auto plug_fn = plug ? reinterpret_cast<int (*)(int)>(dlsym(plug, "plugin_magic")) : nullptr;
  int plug_val = plug_fn ? plug_fn(5) : -1;

  // 4. Test weak-undef == nullptr
  int weak_is_null = (&nonexistent_weak_hook == nullptr) ? 1 : 0;

  // 5. Test custom ELF section __start_mysec .. __stop_mysec spanning TWO TUs
  (void)sec_b_anchor();
  int sec_count = 0;
  int sec_weight_sum = 0;
  for (const MySecEntry* p = __start_mysec; p < __stop_mysec; ++p) {
    ++sec_count;
    sec_weight_sum += p->weight;
  }

  std::printf("order=%s lt_hits=%d year_ok=%d dlsym=%d plug=%d weak_null=%d sec_cnt=%d sec_sum=%d\n",
              g_order, g_localtime_override_hits, year_ok, dlsym_val,
              plug_val, weak_is_null, sec_count, sec_weight_sum);
  std::fflush(stdout);

  if (std::strcmp(g_order, "ctor101,native150,ctor200,ctorDef,nativeDef,main") != 0 ||
      g_localtime_override_hits < 1 || year_ok != 1 ||
      dlsym_val != 43 || plug_val != 57 || weak_is_null != 1 ||
      sec_count != 2 || sec_weight_sum != 300) {
    return 1;
  }
  return 0;
}
""",
        )

        tc.compile_shared_lib(tmp / "plugin.cc", tmp / "libplugin_m3.so", cpp=True, exceptions=False)
        sec_b_o = tc.compile_cxx_bitcode(tmp / "sec_b.cc", tmp / "sec_b.o")
        main_o = tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")
        native_ctor_o = tmp / "native_ctor.o"
        gcc_flags = [f"--gcc-install-dir={tc.GCC_INSTALL_DIR}"] if tc.GCC_INSTALL_DIR else []
        tc.run_cmd([
            tc.CLANGXX, *gcc_flags, "-std=c++23", "-fPIC", "-O2", "-fno-lto",
            "-c", str(tmp / "native_ctor.cc"), "-o", str(native_ctor_o),
        ])
        assert native_ctor_o.read_bytes()[:4] == b"\x7fELF", "expected native ELF object for native_ctor.o"

        manifest = tmp / "shims.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(sec_b_o),
            str(native_ctor_o),
            f"-Wl,-rpath={tmp}",
            "-lstdc++",
            "-ldl",
        ])

        _, _, env = tc.make_session_env(tmp, session_id="m3-shims")
        res = tc.run_cmd(
            [str(bins.llvmvm), "run", "--tier=1", "--no-cache", str(manifest)],
            env=env,
        )
        lines = [ln.strip() for ln in res.stdout.splitlines() if ln.strip()]
        print("Shims output:\n" + "\n".join(lines))
        assert any("order=ctor101,native150,ctor200,ctorDef,nativeDef,main" in ln for ln in lines)
        assert any("year_ok=1 dlsym=43 plug=57 weak_null=1 sec_cnt=2 sec_sum=300" in ln for ln in lines)
        # Verify LIFO atexit order: ATEXIT_2 must appear before ATEXIT_1!
        idx2 = next((i for i, l in enumerate(lines) if l == "ATEXIT_2"), -1)
        idx1 = next((i for i, l in enumerate(lines) if l == "ATEXIT_1"), -1)
        assert idx2 != -1 and idx1 != -1 and idx2 < idx1, f"atexit LIFO order violated: {lines}"

        print("PASS: m3_dlopen_weak_sections (RTLD_NEXT, RTLD_DEFAULT, dlopen, weak=0, __start_/__stop_, ctors/atexit OK)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
