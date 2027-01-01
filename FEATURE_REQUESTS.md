# Feature Requests & Backlog

Tracking prioritized feature requests and engineering improvements for `llvmvm`.

---

## FR-001: JIT Crash Backtrace & Debugger Symbolization

- **Status:** Open
- **Priority:** High

### Problem
JIT-compiled code runs out of anonymous dual-mapped slabs (`/memfd:llvmvm_jit_slab`), so native crash handlers (such as Chromium's `StackTrace` on `SIGSEGV`/`SIGABRT`/`CHECK` failures) and `gdb`/`lldb` print raw unsymbolized addresses like `/memfd:llvmvm_jit_slab (deleted)+0x123456`. Diagnosing crashes in large C++ codebases currently requires manual `LOG`/printf instrumentation or register/offset inspection instead of reading a symbolized stack trace.

### Proposed Design
Implement symbolization in three incremental layers:

1. **In-process crash backtrace symbolization (highest ROI):**
   - Maintain a compact, sorted address-range table `[start, end) -> (symbol_name, module_id)` populated during `JITEngine` / JITLink finalization (and pruned on hotswap/unload).
   - Provide an async-signal-safe lookup path + `dladdr` / crash-handler integration so `SIGSEGV`, `SIGABRT`, and assertion stack dumps resolve JIT PCs to demangled function names (and optionally lazy DWARF `file:line` lookup from the retained bitcode/object metadata on crash).
2. **Offline & profiler symbol maps:**
   - Emit `/tmp/perf-<pid>.map` (opt-in or default-lightweight) for `perf` / external profilers.
   - Add `llvmvm-ctl symbolize <pid> <addr...>` to resolve slab addresses against a live process's address table.
3. **Opt-in GDB/LLDB JIT interface (`--gdb-jit`):**
   - Integrate LLVM ORC's `GDBJITDebugInfoRegistrationPlugin` (`__jit_debug_register_code`) behind an opt-in flag so interactive `gdb`/`lldb` sessions unwind and inspect JIT frames natively without adding per-module ELF/DWARF header overhead to normal runs.

### Acceptance Criteria
- A `SIGSEGV` or `abort()` inside JIT-compiled C++ code prints demangled function names (and module/source info where debug info is present) instead of `/memfd:llvmvm_jit_slab`.
- Minimal RSS/latency overhead on 15k+ module workloads when `--gdb-jit` is disabled.
- Integration test covering crash symbolization across both initial JIT loads and hotswapped modules.

---

## FR-002: Persistent In-Process Test Runner & Live Hotswap Loop

- **Status:** Open
- **Priority:** High

### Problem
Even with `1.5–5s` `.cc` compiles and a pre-`main()` fork-server zygote, multi-cycle test workflows still pay full process startup, test-suite initialization, and zygote restart costs on every edit cycle.

### Proposed Design
- Support a persistent test-runner / browser-host mode where the VM process stays resident across edit cycles, accepts `llvmvm-ctl compile-and-swap` updates in-place (`~100ms` atomic swap), and re-invokes targeted `--gtest_filter` cases without restarting the host process or re-warming JIT slabs.
- Pair with clean fixture/global-state reset boundaries (or lightweight fork-per-test from an already-hotswapped zygote snapshot) so tests remain isolated while amortizing JIT startup to near zero across iterations.

### Acceptance Criteria
- Re-running a filtered unit or browser test after a `.cc` edit completes end-to-end (compile + swap + test execution) without restarting the zygote/runner process.
- Clean rollback and state isolation when a test crashes or fails.

---

## FR-003: Subprocess Zygote Support for Multi-Process Child Roles

- **Status:** Open
- **Priority:** Medium

### Problem
The pre-`main()` test zygote (`llvmvm zygote`) eliminates browser-process JIT startup (cutting `browser_tests` wall time by ~30%), but freshly `execve`'d child processes (`--type=gpu-process`, `--type=renderer`, `--type=utility`, `--type=zygote`) still JITLink 2k–5k modules per process on every test launch.

### Proposed Design
- Extend `llvmvm zygote` warmset recording and fork-server dispatch to support role-keyed warmsets (or a shared common core warmset covering `base`, `mojo`, `v8`, `blink`, `skia`, and `viz`) so child-process launches fork from a pre-JITted image instead of cold-linking via `execve`.

### Acceptance Criteria
- Measurable reduction in per-test `browser_tests` execution time and child-process lazy JITLink counts, with flat COW RSS under parallel test execution.

---

## FR-004: Avoid Transitive Static Host-Generator Relinks in `build-objs`

- **Status:** Open
- **Priority:** Medium

### Problem
In non-component ThinLTO bitcode builds (`is_component_build = false`), editing widely included headers or schema files (e.g., Blink or search-engine definitions) causes `llvmvm-ctl build-objs` to rebuild and ThinLTO-link intermediate native host generator binaries (such as `v8_context_snapshot_generator` and `code_cache_generator`, taking 60–160s each) even though the target test binary itself is never linked.

### Proposed Design
- Investigate separating code-only object targets (`.o`/`.a`/generated headers) from data/snapshot host-generator dependencies in `llvmvm-ctl build-objs` (e.g., an opt-in `--skip-host-generators` or `--objs-only` flag when cached snapshot/data files already exist on disk and are unaffected by the edit).
- Document clearly when skipping host generators is safe vs. when a full `build-objs` is required (e.g., V8 snapshot / Blink IDL layout changes).

### Acceptance Criteria
- Editing non-V8-snapshot headers/schemas no longer triggers 60–160s native ThinLTO host-generator links when using the fast object-only mode.
