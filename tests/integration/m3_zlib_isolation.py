#!/usr/bin/env python3
"""M3 Exit Gate: Host libLLVM zlib vs Guest vendored zlib strict symbol isolation test."""

from __future__ import annotations

import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_zlib_iso_"))
    try:
        # Guest's OWN vendored zlib TU (exact Chromium third_party/zlib pattern!).
        # Host `llvmvm` links `libLLVM.so.23.0git` which pulls in system `libz.so.1`!
        # AND we ALSO pass `-lz` as an external lib in the manifest (just like Chrome's `libs`).
        # Strict guest-first resolution MUST bind guest calls to guest's vendored symbols!
        tc.write_text(
            tmp / "vendored_zlib.c",
            r"""
#include <stdint.h>

const char* zlibVersion(void) {
  return "GUEST-VENDORED-ZLIB-99.9-ISOLATED";
}

unsigned long crc32(unsigned long crc, const unsigned char* buf, unsigned int len) {
  (void)buf;
  return (crc ^ 0xDEADBEEFUL) + (unsigned long)len * 13UL;
}
""",
        )

        tc.write_text(
            tmp / "main.c",
            r"""
#include <stdio.h>
#include <string.h>

extern const char* zlibVersion(void);
extern unsigned long crc32(unsigned long crc, const unsigned char* buf, unsigned int len);

int main(void) {
  const char* ver = zlibVersion();
  const unsigned char msg[] = "chromium-isolation-test";
  unsigned long c = crc32(0x100UL, msg, 23u);
  unsigned long expected = (0x100UL ^ 0xDEADBEEFUL) + 23UL * 13UL;

  printf("zlibVersion=%s crc32=0x%lx expected=0x%lx\n", ver, c, expected);
  if (strcmp(ver, "GUEST-VENDORED-ZLIB-99.9-ISOLATED") != 0) {
    fprintf(stderr, "ISOLATION BREACH: resolved host libz.so.1 zlibVersion() = %s!\n", ver);
    return 1;
  }
  if (c != expected) {
    fprintf(stderr, "ISOLATION BREACH: resolved host libz.so.1 crc32() = 0x%lx!\n", c);
    return 1;
  }
  return 0;
}
""",
        )

        vz_o = tc.compile_c_bitcode(tmp / "vendored_zlib.c", tmp / "vendored_zlib.o")
        main_o = tc.compile_c_bitcode(tmp / "main.c", tmp / "main.o")

        manifest = tmp / "zlib_iso.llvmvm.manifest"
        tc.run_cmd([
            str(bins.llvmvm_index),
            "-o", str(manifest),
            "--base-dir", str(tmp),
            str(main_o),
            str(vz_o),
            "-lz",  # Deliberately present in external libs just like Chrome's link line!
        ])

        for tier in ("0", "1"):
            _, _, env = tc.make_session_env(tmp, session_id=f"m3-zlib-t{tier}")
            res = tc.run_cmd(
                [str(bins.llvmvm), "run", f"--tier={tier}", "--no-cache", str(manifest)],
                env=env,
            )
            print(f"[tier={tier}] {res.stdout.strip()}")
            assert "GUEST-VENDORED-ZLIB-99.9-ISOLATED" in res.stdout

        print("PASS: m3_zlib_isolation (guest vendored zlib strictly isolated from host libLLVM's libz.so.1)")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
