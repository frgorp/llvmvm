#!/usr/bin/env python3
"""M1 Integration: `prewarm-cache`, object cache tier order, hotswap of optimized code, compact warmsets (FR-016)."""

from __future__ import annotations

import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from common import toolchain as tc

APP_H = r"""#pragma once
#include <cstdint>
struct Shape {
  virtual ~Shape();
  virtual int area() const = 0;
};
extern "C" void saxpy(int* __restrict dst, const int* __restrict src, int k, int n);
extern "C" int throw_and_catch(int x);
extern "C" int bump_tls();
extern "C" int shape_area(int side);
extern "C" int version_value();
// Defined as an inline function in helpers.ll, which does not use it itself.
extern "C" int shared_inline(int x);
"""

SOURCES = {
    "loop": r"""#include "app.h"
extern "C" void saxpy(int* __restrict dst, const int* __restrict src, int k, int n) {
  for (int i = 0; i < n; ++i) dst[i] += src[i] * k;
}
""",
    "throws": r"""#include "app.h"
#include <stdexcept>
static __attribute__((noinline)) int fail(int x) {
  if (x > 0) throw std::runtime_error("boom");
  return x;
}
extern "C" int throw_and_catch(int x) {
  try { return fail(x); } catch (const std::runtime_error&) { return -x; }
}
""",
    "tls": r"""#include "app.h"
static thread_local int counter = 40;
extern "C" int bump_tls() { return ++counter; }
""",
    "shapes": r"""#include "app.h"
Shape::~Shape() = default;
struct Square : Shape {
  explicit Square(int s) : side(s) {}
  int area() const override { return side * side; }
  int side;
};
__attribute__((noinline)) static Shape* make(int side) { return new Square(side); }
extern "C" int shape_area(int side) {
  Shape* s = make(side);
  int a = s->area();
  delete s;
  return a;
}
""",
    "main": r"""#include "app.h"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <thread>
#include <vector>
static volatile std::sig_atomic_t stop = 0;
int main(int argc, char** argv) {
  std::vector<int> dst(1000, 1), src(1000);
  for (int i = 0; i < 1000; ++i) src[i] = i;
  saxpy(dst.data(), src.data(), 3, 1000);
  long sum = 0;
  for (int v : dst) sum += v;
  int other_thread = 0;
  bump_tls();
  std::thread([&] { other_thread = bump_tls(); }).join();
  std::printf("sum=%ld caught=%d tls=%d,%d area=%d inline=%d version=%d\n", sum, throw_and_catch(5),
              bump_tls(), other_thread, shape_area(7), shared_inline(21), version_value());
  std::fflush(stdout);
  if (argc < 2) return 0;
  std::signal(SIGTERM, [](int) { stop = 1; });
  while (!stop) {
    std::FILE* f = std::fopen(argv[1], "w");
    std::fprintf(f, "%d\n", version_value());
    std::fclose(f);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return 0;
}
""",
}

HELPERS_LL = """target triple = "x86_64-unknown-linux-gnu"
define linkonce_odr i32 @shared_inline(i32 %x) {
  %r = shl i32 %x, 1
  ret i32 %r
}
define i32 @helpers_anchor() {
  ret i32 0
}
"""


def version_source(n: int) -> str:
    return f'#include "app.h"\nextern "C" int version_value() {{ return {n}; }}\n'


def parse_kv(text: str) -> dict[str, int]:
    line = next(ln for ln in text.splitlines() if ln.startswith("prewarm-cache: "))
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", line)}


def read_warmset(path: Path) -> tuple[set[str], set[str]]:
    lines = path.read_text().splitlines()
    return {ln[2:] for ln in lines if ln.startswith("M ")}, {ln[2:] for ln in lines if ln.startswith("S ")}


def has_packed_int_mul(obj: Path) -> bool:
    asm = tc.run_cmd(["objdump", "-d", "--no-show-raw-insn", str(obj)]).stdout
    return re.search(r"\b(v?pmulld|v?pmuludq)\b", asm) is not None


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m1_prewarm_"))
    proc = None
    try:
        tc.write_text(tmp / "app.h", APP_H)
        tc.write_text(tmp / "helpers.ll", HELPERS_LL)
        objs = [tmp / "helpers.ll"]

        def compile_tu(name: str, text: str, out: str | None = None) -> Path:
            src = tc.write_text(tmp / f"{out or name}.cc", text)
            return tc.compile_cxx_bitcode(
                src, tmp / f"{out or name}.o", exceptions=True, rtti=True, extra_flags=[f"-I{tmp}"]
            )

        for name, text in SOURCES.items():
            objs.append(compile_tu(name, text))
        objs.append(compile_tu("version", version_source(1)))

        manifest = tmp / "app.llvmvm.manifest"
        cache = tmp / "cache"
        plain_cache = tmp / "plain_cache"

        def index() -> None:
            tc.run_cmd([
                str(bins.llvmvm_index), "-o", str(manifest), "--base-dir", str(tmp),
                *map(str, objs), "-lstdc++",
            ])

        def run(tag: str, cache_dir: Path = cache, *flags: str, **extra_env: str) -> tuple[str, dict[str, int], dict[str, int]]:
            _, _, env = tc.make_session_env(tmp, session_id=f"m1-prewarm-{tag}")
            env.update({"LLVMVM_PROFILE": "1", **extra_env})
            r = tc.run_cmd([str(bins.llvmvm), "run", f"--cache-dir={cache_dir}", *flags, str(manifest)], env=env)
            line = next(ln for ln in r.stderr.splitlines() if "[llvmvm:prof" in ln and " exit]" in ln)
            counts = []
            for field in ("hits", "compiled"):
                text = re.search(rf"\b{field}=(\S+)", line).group(1)
                counts.append({k: int(v) for k, v in (p.split(":") for p in text.split(","))})
            return r.stdout, counts[0], counts[1]

        def prewarm(*args: str, check: bool = True) -> subprocess.CompletedProcess:
            return tc.run_cmd(
                [str(bins.llvmvm), "prewarm-cache", str(manifest), f"--cache-dir={cache}", *args], check=check
            )

        index()
        want = "sum=1499500 caught=-5 tls=42,41 area=49 inline=42 version=1\n"

        # 1. Without prewarming: misses compile fast code.
        out, hits, compiled = run("plain", plain_cache)
        assert out == want, out
        assert hits["postlink"] == 0 and compiled["postlink"] == 0 and compiled["O0"] > 0, (hits, compiled)
        loaded = sum(compiled.values())
        assert not any(has_packed_int_mul(o) for o in plain_cache.rglob("*.o")), "pre-link code is already vectorized"

        # 2. Prewarming is resumable and idempotent.
        first = parse_kv(prewarm("--opt=2", "--limit", "2").stdout)
        total = first["selected"]
        assert first["compiled"] == 2 and first["remaining"] == total - 2 and first["failed"] == 0, first
        second = parse_kv(prewarm("--opt", "2", "-j", "4").stdout)
        assert (second["cached"], second["compiled"], second["remaining"]) == (2, total - 2, 0), second
        third = parse_kv(prewarm().stdout)
        assert (third["cached"], third["compiled"]) == (total, 0), third
        assert any(has_packed_int_mul(o) for o in cache.rglob("*.o")), "post-link code is not vectorized"
        print(f"1. prewarm-cache OK ({total} modules, resumed after --limit)")

        # 3. Optimized objects win and behave the same (exceptions, TLS, vtables, inline functions).
        out, hits, compiled = run("warm")
        assert out == want, out
        assert hits["postlink"] == loaded and sum(compiled.values()) == 0, (hits, compiled)
        out, hits, compiled = run("disabled", LLVMVM_NO_POSTLINK_CACHE="1")
        assert out == want and hits["postlink"] == 0 and compiled["O0"] > 0, (out, hits, compiled)
        # Now both tiers are cached, and the better one must still win.
        out, hits, _ = run("both")
        assert out == want and hits["postlink"] == loaded and hits["O0"] == 0, (out, hits)
        out, hits, _ = run("opt0", cache, "--opt=0")
        assert out == want and hits["postlink"] == 0, (out, hits)
        print("2. Tier order OK")

        # 4. An edited module falls back to fast code until it is prewarmed again.
        compile_tu("version", version_source(2))
        index()
        want = want.replace("version=1", "version=2")
        out, hits, compiled = run("edited")
        assert out == want, out
        assert hits["postlink"] == loaded - sum(compiled.values()) and 0 < compiled["O0"] < loaded, (hits, compiled)
        out, hits, compiled = run("edited-again")
        assert out == want and hits["O0"] > 0 and sum(compiled.values()) == 0, (out, hits, compiled)
        again = parse_kv(prewarm().stdout)
        assert again["compiled"] > 0 and again["cached"] + again["compiled"] == total, again
        out, hits, compiled = run("upgraded")
        assert out == want and hits["postlink"] == loaded and sum(compiled.values()) == 0, (out, hits, compiled)
        print("3. Edited module fallback and upgrade OK")

        # 5. Warmsets: a run that starts warm records all modules, but only the new symbols.
        cold_ws, warm_ws = tmp / "cold.warmset", tmp / "warm.warmset"
        run("rec-cold", LLVMVM_RECORD_WARMSET=str(cold_ws))
        out, _, _ = run("rec-warm", cache, f"--warmset={cold_ws}", LLVMVM_RECORD_WARMSET=str(warm_ws))
        assert out == want, out
        cold_m, cold_s = read_warmset(cold_ws)
        warm_m, warm_s = read_warmset(warm_ws)
        assert cold_m <= warm_m, cold_m - warm_m
        assert "version_value" in cold_s and "version_value" not in warm_s, (cold_s, warm_s)
        assert len(warm_s) < len(cold_s), (len(cold_s), len(warm_s))
        out, _, _ = run("use-warm", cache, f"--warmset={warm_ws}")
        assert out == want, out
        print(f"4. Compact warmset OK ({len(cold_s)} -> {len(warm_s)} symbols)")

        # 6. Warmset selection and argument errors.
        ws = tc.write_text(tmp / "one.warmset", "LLVMWS01\nM loop.o#0\nM gone.o#0\n")
        one = parse_kv(prewarm("--warmset", str(ws)).stdout)
        assert (one["selected"], one["cached"], one["unknown"]) == (1, 1, 1), one
        (tmp / "empty").mkdir()
        for bad in (["--opt=3"], ["--limit=x"], ["--warmset-dir", str(tmp / "empty")], ["--warmset"], ["--bogus"]):
            r = prewarm(*bad, check=False)
            assert r.returncode == 2 and "[llvmvm:prewarm]" in r.stderr, (bad, r.returncode, r.stderr)
        r = prewarm("--warmset", str(tmp / "missing.warmset"), check=False)
        assert r.returncode == 1, r.stderr
        print("5. Warmset selection and argument checks OK")

        # 7. Hotswap a function whose running code came from the optimized tier.
        sid, ctrl_dir, env = tc.make_session_env(tmp, session_id="m1-prewarm-swap")
        state = tmp / "state.txt"
        proc = subprocess.Popen(
            [str(bins.llvmvm), "run", f"--cache-dir={cache}", str(manifest), "--", str(state)],
            env={**os.environ, **env}, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
        )

        def wait_version(n: int) -> None:
            deadline = time.monotonic() + 20
            while not (state.exists() and state.read_text() == f"{n}\n"):
                assert proc.poll() is None, proc.stderr.read()
                assert time.monotonic() < deadline, f"version {n} never showed up"
                time.sleep(0.03)

        pid = tc.wait_for_procs(ctrl_dir, sid)[0]["pid"]
        wait_version(2)
        new_obj = compile_tu("version", version_source(3), out="version_v3")
        tc.run_cmd(
            [str(bins.llvmvm_ctl), "swap", "--pid", str(pid), "--module", "version.o#0", str(new_obj)], env=env
        )
        wait_version(3)
        proc.send_signal(signal.SIGTERM)
        _, err = proc.communicate(timeout=15)
        assert proc.returncode == 0, err
        print("6. Hotswap of an optimized module OK")

        print("PASS: m1_prewarm_cache")
        return 0
    finally:
        if proc is not None and proc.poll() is None:
            proc.kill()
            proc.wait()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
