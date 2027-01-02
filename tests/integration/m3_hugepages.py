#!/usr/bin/env python3
"""M3 Regression: JIT code slabs on 2 MiB pages, with and without kernel support, across fork()."""

from __future__ import annotations

import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc

NUM_CHUNKS = 24  # ~250 KiB of code each, so the code slabs fill up several times.

MAIN_CC = r"""
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

@DECLS@
static int (*const kChunks[])(int) = {@NAMES@};
constexpr int kCount = sizeof(kChunks) / sizeof(kChunks[0]);

static int sum(int from, int to, int x) {
  int s = 0;
  for (int i = from; i < to; ++i) s += kChunks[i](x);
  return s;
}

// Huge-page-backed KiB of executable JIT slabs.
static long huge_kb() {
  FILE* f = fopen("/proc/self/smaps", "r");
  char line[512];
  bool in_code = false;
  long total = 0, kb;
  while (f && fgets(line, sizeof line, f)) {
    unsigned long a, b;
    char perms[8];
    if (sscanf(line, "%lx-%lx %7s", &a, &b, perms) == 3) {
      in_code = perms[2] == 'x' && strstr(line, "llvmvm_jit_slab");
    } else if (in_code && sscanf(line, "ShmemPmdMapped: %ld", &kb) == 1) {
      total += kb;
    }
  }
  if (f) fclose(f);
  return total;
}

int main() {
  // Leave the last chunks for the forked children, which then link them concurrently.
  const int shared = kCount - 8;
  printf("parent=%d\n", sum(0, shared, 1));
  printf("huge_kb=%ld\n", huge_kb());
  fflush(stdout);
  pid_t pids[3];
  for (int c = 0; c < 3; ++c) {
    pids[c] = fork();
    if (pids[c] == 0) {
      const int got = sum(0, kCount, c);
      _exit(got == @PER_CHUNK_SUM@ + kCount * c ? 10 + c : 1);
    }
  }
  for (int c = 0; c < 3; ++c) {
    int st = 0;
    waitpid(pids[c], &st, 0);
    printf("child%d=%d\n", c, WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
  }
  printf("again=%d\n", sum(0, kCount, 1));
  return 0;
}
"""

CHUNK_CC = r"""
int chunk@I@(int x) {
  asm volatile("jmp 1f\n .fill 250000, 1, 0x90\n 1:");
  return x + @I@;
}
"""


def kernel_supports_huge_memfd() -> bool:
    try:
        mode = Path("/sys/kernel/mm/transparent_hugepage/shmem_enabled").read_text()
    except OSError:
        return False
    return re.search(r"\[(always|within_size|advise|force)\]", mode) is not None


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]), need_ctl=False)
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_huge_"))
    try:
        n = NUM_CHUNKS
        src = (MAIN_CC.replace("@DECLS@", "\n".join(f"int chunk{i}(int);" for i in range(n)))
               .replace("@NAMES@", ", ".join(f"chunk{i}" for i in range(n)))
               .replace("@PER_CHUNK_SUM@", str(sum(range(n)))))
        tc.write_text(tmp / "main.cc", src)
        objs = [tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")]
        for i in range(n):
            tc.write_text(tmp / f"chunk{i}.cc", CHUNK_CC.replace("@I@", str(i)))
            objs.append(tc.compile_cxx_bitcode(tmp / f"chunk{i}.cc", tmp / f"chunk{i}.o"))
        manifest = tmp / "app.llvmvm.manifest"
        tc.run_cmd([bins.llvmvm_index, "--base-dir", tmp, "-o", manifest, *[o.name for o in objs]],
                   cwd=tmp)

        shared = n - 8
        want = {"parent": shared + sum(range(shared)), "again": n + sum(range(n)),
                "child0": 10, "child1": 11, "child2": 12}

        def run(flags: list[str], env: dict[str, str]) -> int:
            _, _, session = tc.make_session_env(tmp)
            env = {"LLVMVM_CACHE_DIR": str(tmp / "cache"), "LLVMVM_HUGEPAGES": "", **session, **env}
            res = tc.run_cmd([bins.llvmvm, "run", *flags, manifest], env=env)
            got = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", res.stdout)}
            huge = got.pop("huge_kb")
            assert got == want, f"{flags} {env}: {got} != {want}"
            return huge

        assert run(["--no-hugepages"], {}) == 0
        assert run([], {"LLVMVM_HUGEPAGES": "0"}) == 0
        huge = run([], {})
        if not kernel_supports_huge_memfd():
            assert huge == 0, huge
            print("huge pages unsupported by this kernel: fallback to 4 KiB pages OK")
        elif huge == 0:
            # Allowed: the kernel falls back when no free 2 MiB block is available.
            print("WARNING: kernel had no huge pages to give; only the fallback was tested")
        else:
            assert huge % 2048 == 0, huge
            print(f"huge-page code slabs OK ({huge} KiB)")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("m3_hugepages PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
