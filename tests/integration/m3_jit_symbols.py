#!/usr/bin/env python3
"""M3 Regression: JIT symbolization (crash backtraces, dladdr, perf map, symbolize RPC, --gdb-jit)."""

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

HEADER = "[llvmvm] Symbolized JIT backtrace"

MAIN_CC = r"""
#include <dlfcn.h>
#include <execinfo.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define NOINLINE __attribute__((noinline))

namespace app {
int live_value(int x);  // worker.cc (hotswapped)

struct Widget {
  NOINLINE int poke(volatile int* p) { int v = *p; return v + 1; }
  NOINLINE int fail() { abort(); }
  NOINLINE int call(int (*fn)()) { int v = fn(); return v + 1; }
  NOINLINE int trap() { __builtin_debugtrap(); return 1; }
  NOINLINE int overflow(int n) {
    volatile char pad[4096];
    pad[n % 4096] = (char)n;
    return overflow(n + 1) + pad[0];
  }
  template <typename T> NOINLINE int poke_as(volatile T* p) { int v = (int)*p; return v + 2; }
};
}  // namespace app

NOINLINE static int crash_dispatch(const char* mode) {
  app::Widget w;
  int r = 0;
  if (!strcmp(mode, "segv")) r = w.poke(nullptr);
  if (!strcmp(mode, "template")) r = w.poke_as<long>(nullptr);
  if (!strcmp(mode, "abort")) r = w.fail();
  if (!strcmp(mode, "nullcall")) r = w.call(nullptr);
  if (!strcmp(mode, "trap")) r = w.trap();
  if (!strcmp(mode, "overflow")) r = w.overflow(1);
  if (!strcmp(mode, "swapped")) r = app::live_value(-1);
  return r + 1;
}

static void say(const char* s) { (void)!write(2, s, strlen(s)); }

// Like Chromium's StackDumpSignalHandler: report, reset to SIG_DFL, re-raise.
static void dump_handler(int sig, siginfo_t*, void*) {
  say("GUEST_DUMP\n");
  signal(sig, SIG_DFL);
  raise(sig);
}

// Like Chromium's browser tests: report, then end the process without re-raising.
static void exit_handler(int sig) {
  say("GUEST_DUMP\n");
  _exit(128 + sig);
}

// Probes memory by jumping out of the handler, then exits normally much later.
static sigjmp_buf g_probe;
static void probe_handler(int) { siglongjmp(g_probe, 1); }
NOINLINE static void exit_deep(int n) {
  volatile char pad[256];
  pad[n] = 1;
  if (n == 0) _exit(7);
  exit_deep(n - 1);
  pad[n] = 2;
}

// Like a WebAssembly guard page trap: fix the fault and resume.
static char* g_page;
static int g_traps;
static void trap_handler(int, siginfo_t* info, void*) {
  if (info->si_addr != g_page) _exit(99);
  ++g_traps;
  mprotect(g_page, 4096, PROT_READ | PROT_WRITE);
}

static int recover() {
  struct sigaction sa = {}, old = {}, seen = {};
  sa.sa_sigaction = trap_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, &old);
  sigaction(SIGSEGV, nullptr, &seen);
  if (old.sa_handler != SIG_DFL || seen.sa_sigaction != trap_handler || seen.sa_flags != SA_SIGINFO) {
    return 98;
  }
  for (int i = 0; i < 3; ++i) {
    mprotect(g_page, 4096, PROT_NONE);
    app::Widget().poke(reinterpret_cast<int*>(g_page));
  }
  printf("traps=%d\n", g_traps);
  return 0;
}

NOINLINE static int introspect() {
  void* pcs[16];
  int n = backtrace(pcs, 16);
  Dl_info info = {};
  int ok = dladdr(pcs[0], &info);
  printf("dladdr_pc=%d %s %d\n", ok, info.dli_sname ? info.dli_sname : "-",
         info.dli_saddr <= pcs[0]);
  ok = dladdr(reinterpret_cast<void*>(&app::live_value), &info);
  printf("dladdr_fn=%d %s [%s] exact=%d\n", ok, info.dli_sname, info.dli_fname,
         info.dli_saddr == reinterpret_cast<void*>(&app::live_value));
  ok = dladdr(reinterpret_cast<void*>(&getpid), &info);
  printf("dladdr_libc=%d %s\n", ok, strstr(info.dli_fname, "libc") ? "libc" : info.dli_fname);
  char** syms = backtrace_symbols(pcs, n);
  for (int i = 0; i < n; ++i) printf("bt: %s\n", syms[i]);
  free(syms);
  fflush(stdout);
  backtrace_symbols_fd(pcs, 1, 1);
  return 0;
}

int main(int argc, char** argv) {
  const char* mode = argc > 1 ? argv[1] : "";
  g_page = (char*)mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (!strcmp(mode, "recover")) return recover();
  if (!strcmp(mode, "introspect")) return introspect();
  if (!strcmp(mode, "recover_then_crash")) {
    if (int rc = recover()) return rc;
    signal(SIGSEGV, SIG_DFL);
    return crash_dispatch("segv");
  }
  if (!strcmp(mode, "probe")) {
    signal(SIGSEGV, probe_handler);
    if (sigsetjmp(g_probe, 1) == 0) app::Widget().poke(nullptr);
    exit_deep(20);
  }
  if (!strcmp(mode, "exit_handler")) {
    signal(SIGSEGV, exit_handler);
    return crash_dispatch("segv");
  }
  if (!strncmp(mode, "guest_", 6)) {
    struct sigaction sa = {};
    sa.sa_sigaction = dump_handler;
    sa.sa_flags = SA_SIGINFO | (int)SA_RESETHAND;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGABRT, &sa, nullptr);
    return crash_dispatch(mode + 6);
  }
  if (!strcmp(mode, "fork")) {
    pid_t pid = fork();
    if (pid == 0) return crash_dispatch("segv");
    int st = 0;
    waitpid(pid, &st, 0);
    printf("child=%d sig=%d\n", (int)pid, WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    return 0;
  }
  if (!strcmp(mode, "serve")) {
    printf("pc=%p value=%d\n", reinterpret_cast<void*>(&app::live_value), app::live_value(1));
    fflush(stdout);
    char line[64];
    while (fgets(line, sizeof line, stdin)) {
      if (line[0] == 'c') return crash_dispatch("swapped");
      printf("value=%d\n", app::live_value(1));
      fflush(stdout);
    }
    return 0;
  }
  return crash_dispatch(mode);
}
"""

WORKER_CC = r"""
namespace app {
__attribute__((noinline)) static int @HELPER@(volatile int* p) { int v = *p; return v + 1; }
__attribute__((noinline)) int live_value(int x) {
  if (x < 0) return @HELPER@(nullptr) + 1;
  return x + @BASE@;
}
}  // namespace app
"""


class Session:
    def __init__(self, bins: tc.BuildBins, tmp: Path, manifest: Path) -> None:
        self.bins, self.tmp, self.manifest = bins, tmp, manifest

    def cmd(self, mode: str, flags: list[str]) -> tuple[list[str], dict[str, str]]:
        sid, _, env = tc.make_session_env(self.tmp, session_id=f"sym-{mode}-{time.monotonic_ns()}")
        full = {k: v for k, v in os.environ.items() if not k.startswith("LLVMVM_")}
        full.update(env, LLVMVM_CACHE_DIR=str(self.tmp / "cache"))
        return [str(self.bins.llvmvm), "run", *flags, str(self.manifest), "--", mode], full

    def run(self, mode: str, *flags: str) -> subprocess.CompletedProcess:
        cmd, env = self.cmd(mode, list(flags))
        return subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60)


def expect_trace(res: subprocess.CompletedProcess, sig: int, *frames: str) -> list[str]:
    """Checks the exit signal and that `frames` are the innermost JIT frames, in order."""
    assert res.returncode == -sig, f"rc={res.returncode}, want {-sig}\n{res.stderr}"
    assert res.stderr.count(HEADER) == 1, res.stderr
    lines = res.stderr.split(HEADER, 1)[1].splitlines()
    assert lines[0] == f" (signal {sig}):", lines[0]
    jit = [l for l in lines[1:] if re.match(r"#\d+ 0x[0-9a-f]{12} \S.*\+0x[0-9a-f]+ \[.*#\d+\]", l)]
    got = [re.sub(r"^#\d+ 0x[0-9a-f]+ (.*)\+0x[0-9a-f]+ \[.*$", r"\1", l) for l in jit]
    assert got[: len(frames)] == list(frames), f"want {frames}\n{res.stderr}"
    assert "llvmvm_jit_slab" not in res.stderr, res.stderr
    return jit


def test_crashes(s: Session) -> None:
    tail = ("crash_dispatch", "main")
    jit = expect_trace(s.run("segv"), signal.SIGSEGV, "app::Widget::poke", *tail)
    assert "[main.o#" in jit[0], jit
    expect_trace(s.run("template"), signal.SIGSEGV, "app::Widget::poke_as<...>", *tail)
    expect_trace(s.run("abort"), signal.SIGABRT, "app::Widget::fail", *tail)
    expect_trace(s.run("trap"), signal.SIGTRAP, "app::Widget::trap", *tail)
    # The faulting PC is null, so frame 0 is unknown and unwinding restarts at the caller.
    expect_trace(s.run("nullcall"), signal.SIGSEGV, "app::Widget::call", *tail)
    expect_trace(s.run("overflow"), signal.SIGSEGV, "app::Widget::overflow")
    expect_trace(s.run("segv", "--opt=0"), signal.SIGSEGV, "app::Widget::poke", *tail)
    # Without unwind tables, frames are found through frame pointers.
    nt = Session(s.bins, s.tmp, s.tmp / "no_tables.llvmvm.manifest")
    for mode, sig, fn in (("segv", signal.SIGSEGV, "poke"), ("abort", signal.SIGABRT, "fail"),
                          ("nullcall", signal.SIGSEGV, "call")):
        expect_trace(nt.run(mode), sig, f"app::Widget::{fn}", *tail)
    res = nt.run("exit_handler")
    assert res.returncode == 128 + signal.SIGSEGV, res
    res.returncode = -signal.SIGSEGV
    expect_trace(res, signal.SIGSEGV, "app::Widget::poke", *tail)

    off = s.run("segv", "--no-crash-symbolizer")
    assert off.returncode == -signal.SIGSEGV and HEADER not in off.stderr, off.stderr
    print("crash traces OK")


def test_guest_handlers(s: Session) -> None:
    for mode, sig, fn in (("guest_segv", signal.SIGSEGV, "app::Widget::poke"),
                          ("guest_abort", signal.SIGABRT, "app::Widget::fail")):
        res = s.run(mode)
        expect_trace(res, sig, fn, "crash_dispatch", "main")
        assert res.stderr.count("GUEST_DUMP") == 1, res.stderr
        assert res.stderr.index("GUEST_DUMP") < res.stderr.index(HEADER), res.stderr

    res = s.run("exit_handler")
    assert res.returncode == 128 + signal.SIGSEGV, res
    res.returncode = -signal.SIGSEGV
    expect_trace(res, signal.SIGSEGV, "app::Widget::poke", "crash_dispatch", "main")
    assert res.stderr.index("GUEST_DUMP") < res.stderr.index(HEADER), res.stderr

    res = s.run("probe")
    assert res.returncode == 7 and res.stderr == "", res

    res = s.run("recover")
    assert res.returncode == 0 and res.stdout == "traps=3\n" and res.stderr == "", res
    res = s.run("recover_then_crash")
    assert res.stdout == "", res.stdout  # Killed before stdio flushed
    expect_trace(res, signal.SIGSEGV, "app::Widget::poke", "crash_dispatch", "main")

    res = s.run("fork")
    assert res.returncode == 0 and "sig=11" in res.stdout and res.stderr.count(HEADER) == 1, res
    assert "app::Widget::poke+" in res.stderr, res.stderr
    print("guest handler chaining OK")


def test_introspection(s: Session) -> None:
    res = s.run("introspect")
    assert res.returncode == 0, res
    out = res.stdout
    assert "dladdr_pc=1 _ZL10introspectv 1" in out, out
    assert re.search(r"dladdr_fn=1 _ZN3app10live_valueEi \[worker\.o#\d+\] exact=1", out), out
    assert "dladdr_libc=1 libc" in out, out
    frames = re.findall(r"^(?:bt: )?main\.o#\d+\((\w+)\+0x[0-9a-f]+\) \[0x[0-9a-f]+\]$", out, re.M)
    assert frames == ["_ZL10introspectv", "main", "_ZL10introspectv"], out
    print("dladdr/backtrace_symbols OK")


def test_perf_map(s: Session) -> None:
    cmd, env = s.cmd("fork", ["--perf-map"])
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    out, _ = proc.communicate(timeout=60)
    child = int(re.search(r"child=(\d+)", out).group(1))
    maps = [Path(f"/tmp/perf-{pid}.map") for pid in (proc.pid, child)]
    try:
        for m in maps:  # A forked child writes its own map, including inherited code.
            text = m.read_text()
            assert re.search(r"^[0-9a-f]+ [0-9a-f]+ app::Widget::poke\(int volatile\*\)$", text, re.M), text
            assert re.search(r"^[0-9a-f]+ [0-9a-f]+ main$", text, re.M), text
            assert "$llvmvm" not in text, text
    finally:
        for m in maps:
            m.unlink(missing_ok=True)
    print("perf map OK")


def test_symbolize_and_hotswap(s: Session, v2: Path) -> None:
    sid, ctrl, _ = tc.make_session_env(s.tmp, session_id="sym-serve")
    cmd, env = s.cmd("serve", [f"--session={sid}"])
    env["LLVMVM_SESSION"] = sid
    proc = subprocess.Popen(cmd, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, text=True)
    try:
        line = proc.stdout.readline()
        pc = re.match(r"pc=(0x[0-9a-f]+) value=101", line).group(1)
        sock = tc.wait_for_procs(ctrl, sid)[0]["socket_path"]

        def symbolize(addrs: list[str]) -> list[dict]:
            r = tc.send_jsonrpc(sock, "symbolize", {"addresses": addrs})
            assert r["result"]["pid"] == proc.pid, r
            return r["result"]["frames"]

        f = symbolize([pc, str(int(pc, 16)), "0x10"])
        assert f[0] == f[1] and f[0]["found"] and f[0]["address"] == pc, f
        assert f[0]["symbol"] == "_ZN3app10live_valueEi", f
        assert f[0]["demangled"] == "app::live_value(int)", f
        assert f[0]["module"].startswith("worker.o#") and f[0]["offset"] == 0, f
        assert f[0]["generation"] == 1 and not f[2]["found"], f
        assert "error" in tc.send_jsonrpc(sock, "symbolize", {"addresses": ["xyz"]})
        assert "error" in tc.send_jsonrpc(sock, "symbolize", {})

        cli = subprocess.run([str(s.bins.llvmvm_ctl), "symbolize", str(proc.pid), pc],
                             env=env, capture_output=True, text=True, timeout=30)
        assert cli.returncode == 0 and "app::live_value(int)" in cli.stdout, cli

        r = tc.send_jsonrpc(sock, "swap", {"bitcode_path": str(v2), "module_id": f[0]["module"]})
        assert "error" not in r, r
        proc.stdin.write("v\n")
        proc.stdin.flush()
        assert proc.stdout.readline() == "value=201\n"
        assert symbolize([pc])[0]["generation"] == 2

        _, err = proc.communicate("c\n", timeout=30)
        res = subprocess.CompletedProcess(cmd, proc.returncode, "", err)
        jit = expect_trace(res, signal.SIGSEGV, "app::helper_v2", "app::live_value",
                           "crash_dispatch", "main")
        assert jit[0].endswith("(gen 2)") and jit[1].endswith("(gen 2)"), jit
        assert "(gen" not in jit[2], jit
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    print("symbolize RPC and hotswapped frames OK")


def test_gdb_jit(s: Session) -> None:
    res = s.run("introspect", "--gdb-jit")
    assert res.returncode == 0 and "unavailable" not in res.stderr, res
    expect_trace(s.run("segv", "--gdb-jit"), signal.SIGSEGV, "app::Widget::poke")

    gdb = shutil.which("gdb")
    if not gdb:
        print("--gdb-jit boots OK (gdb not installed, backtrace not checked)")
        return
    cmd, env = s.cmd("segv", ["--gdb-jit", "--no-crash-symbolizer"])
    env["DEBUGINFOD_URLS"] = ""
    res = subprocess.run([gdb, "-q", "-batch", "-nx", "-ex", "run", "-ex", "bt", "--args", *cmd],
                         env=env, capture_output=True, text=True, timeout=110)
    if "ptrace" in res.stderr:
        print("--gdb-jit boots OK (ptrace not permitted, backtrace not checked)")
        return
    assert re.search(r"#0 .*app::Widget::poke", res.stdout), res.stdout + res.stderr
    assert re.search(r"#\d .*crash_dispatch", res.stdout), res.stdout
    print("--gdb-jit OK, including a gdb backtrace")


def main() -> int:
    bins = tc.locate_build_bins(tc.parse_build_dir_arg(sys.argv[1:]))
    tmp = Path(tempfile.mkdtemp(prefix="llvmvm_m3_sym_"))
    try:
        tc.write_text(tmp / "main.cc", MAIN_CC)
        objs = [tc.compile_cxx_bitcode(tmp / "main.cc", tmp / "main.o")]
        for name, helper, base in (("worker", "helper_v1", 100), ("worker_v2", "helper_v2", 200)):
            src = WORKER_CC.replace("@HELPER@", helper).replace("@BASE@", str(base))
            tc.write_text(tmp / f"{name}.cc", src)
            tc.compile_cxx_bitcode(tmp / f"{name}.cc", tmp / f"{name}.o")
        objs.append(tmp / "worker.o")
        manifest = tmp / "app.llvmvm.manifest"
        tc.run_cmd([bins.llvmvm_index, "--base-dir", tmp, "-o", manifest, *[o.name for o in objs]],
                   cwd=tmp)
        no_tables = ["-fno-asynchronous-unwind-tables", "-fno-unwind-tables",
                     "-fno-omit-frame-pointer", "-mno-omit-leaf-frame-pointer"]
        for name in ("main", "worker"):
            tc.compile_cxx_bitcode(tmp / f"{name}.cc", tmp / f"{name}_nt.o", extra_flags=no_tables)
        tc.run_cmd([bins.llvmvm_index, "--base-dir", tmp, "-o", tmp / "no_tables.llvmvm.manifest",
                    "main_nt.o", "worker_nt.o"], cwd=tmp)
        s = Session(bins, tmp, manifest)
        test_crashes(s)
        test_guest_handlers(s)
        test_introspection(s)
        test_perf_map(s)
        test_symbolize_and_hotswap(s, tmp / "worker_v2.o")
        test_gdb_jit(s)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("m3_jit_symbols PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
