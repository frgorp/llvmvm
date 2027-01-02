# Feature Requests & Backlog

Tracking prioritized feature requests and engineering improvements for `llvmvm`.

---

## FR-001: JIT Crash Backtrace & Debugger Symbolization

- **Status:** Done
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

- **Status:** Done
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

- **Status:** Done
- **Priority:** Medium

### Problem
The pre-`main()` test zygote (`llvmvm zygote`) eliminates browser-process JIT startup (cutting `browser_tests` wall time by ~30%), but freshly `execve`'d child processes (`--type=gpu-process`, `--type=renderer`, `--type=utility`, `--type=zygote`) still JITLink 2k–5k modules per process on every test launch.

### Proposed Design
- Extend `llvmvm zygote` warmset recording and fork-server dispatch to support role-keyed warmsets (or a shared common core warmset covering `base`, `mojo`, `v8`, `blink`, `skia`, and `viz`) so child-process launches fork from a pre-JITted image instead of cold-linking via `execve`.

### Acceptance Criteria
- Measurable reduction in per-test `browser_tests` execution time and child-process lazy JITLink counts, with flat COW RSS under parallel test execution.

---

## FR-004: Avoid Transitive Static Host-Generator Relinks in `build-objs`

- **Status:** Done
- **Priority:** Medium

### Problem
In non-component ThinLTO bitcode builds (`is_component_build = false`), editing widely included headers or schema files (e.g., Blink or search-engine definitions) causes `llvmvm-ctl build-objs` to rebuild and ThinLTO-link intermediate native host generator binaries (such as `v8_context_snapshot_generator` and `code_cache_generator`, taking 60–160s each) even though the target test binary itself is never linked.

### Proposed Design
- Investigate separating code-only object targets (`.o`/`.a`/generated headers) from data/snapshot host-generator dependencies in `llvmvm-ctl build-objs` (e.g., an opt-in `--skip-host-generators` or `--objs-only` flag when cached snapshot/data files already exist on disk and are unaffected by the edit).
- Document clearly when skipping host generators is safe vs. when a full `build-objs` is required (e.g., V8 snapshot / Blink IDL layout changes).

### Acceptance Criteria
- Editing non-V8-snapshot headers/schemas no longer triggers 60–160s native ThinLTO host-generator links when using the fast object-only mode.

---

## FR-005: Multi-Role Unified Warmset Recording & Auto-Merge

- **Status:** Done
- **Priority:** High

### Problem
Subprocess child delegation (`--share-subproc-zygote`) currently preloads a single browser-recorded warmset (~16k modules), cutting `browser_tests` median test time from ~36s to ~19s. However, delegated child processes (`--type=utility`, `--type=zygote`, and forked GPU/renderer children) still lazily JITLink role-specific modules (networking, Blink, Skia, Viz) on every test launch.

### Proposed Design
- Add an automatic multi-role warmset recorder (`LLVMVM_RECORD_WARMSET_DIR=<dir>`) that lets browser, utility, zygote, GPU, and renderer processes each dump their loaded module/symbol sets cleanly on exit without clobbering one another.
- Add `llvmvm-ctl merge-warmsets` (or auto-directory loading in `llvmvm zygote --warmset-dir <dir>`) reusing `mergeWarmsetFiles()` so a single COW zygote preloads the union of browser + child-role hot modules once into flat shared memory.

### Acceptance Criteria
- Recording across a single multi-process browser test run produces per-role warmsets that merge cleanly without duplicates.
- Measurable reduction in `browser_tests` per-test p50 wall time and child-process lazy JITLink counts, keeping flat COW RSS under parallel test execution.

---

## FR-006: Persistent Shadow Graph Cache & Isolated Object Overlay (`LLVMVM_OBJ_OVERLAY_DIR`)

- **Status:** Done
- **Priority:** High

### Problem
Two build-integration frictions surfaced during multi-cycle benchmarks:
1. `llvmvm-ctl build-objs --skip-host-generators` re-scans and rewrites a fresh temporary shadow Ninja graph on every invocation (~2–5s overhead) and uses a unique `-f llvmvm_nolink_<pid>.ninja` filename each time, forcing build runners to re-parse/invalidate manifest state.
2. `llvmvm-ctl compile --in-place` overwrites `.o` files directly inside the Ninja output directory without updating `.o.d` depfiles or build-runner filesystem state caches, which can cause a subsequent `build-objs` invocation to miss order-only generated headers on externally modified targets.

### Proposed Design
1. **Persistent shadow graph cache:** Cache the generated no-link/skip-host-generators Ninja graph at deterministic paths under `<out-dir>/.llvmvm_nolink_cache/` keyed by `(target, flags, build.ninja mtime/size)`, regenerating only when `build.ninja` changes (`~10 ms` cache hit).
2. **Isolated object overlay (`LLVMVM_OBJ_OVERLAY_DIR`):** Support compiling `.cc` edits into a dedicated overlay directory (`llvmvm-ctl compile --overlay-dir <dir>`), with `JITEngine`, `ObjectCache`, and `--hotswap-on-stale` transparently checking `<overlay_dir>/<rel_obj>` before `<out_dir>/<rel_obj>`. Because the build system's `obj/` tree is never mutated externally, subsequent `build-objs` runs stay 100% consistent (and `build-objs` can clear stale overlay entries for rebuilt objects automatically).

### Acceptance Criteria
- Warm `build-objs --skip-host-generators` shadow overhead drops from 2–5s to < 50ms.
- `llvmvm-ctl compile --overlay-dir` + `--hotswap-on-stale` picks up edits cleanly without modifying `<out-dir>/obj/`, and a follow-up `build-objs` succeeds with zero missing-header errors.
- Integration tests covering both persistent shadow cache invalidation and overlay precedence/hotswap.

---

## FR-007: Incremental Warmset Growth & Post-Init Unit-Test Checkpointing

- **Status:** Done
- **Priority:** High

### Problem
A pre-`main()` persistent zygote slashes unit-test suites whose modules are already in the warmset (e.g., 92 storage tests drop from 9.4s to 1.48s), but running a different filter in the same binary still hits a 15–20s cold tail on the first test that touches unpreloaded modules, and every forked run still re-executes static constructors and test-framework initialization.

### Proposed Design
1. **Incremental warmset append/refresh:** Allow a persistent zygote (or `llvmvm-ctl warmset-add <pid> <module_or_warmset>`) to absorb newly materialized modules discovered by child runs into the resident zygote between forks (single-threaded, COW-shared for all subsequent forks) so the warmset converges automatically to the active working set.
2. **Post-ctor / pre-test checkpointing (opt-in `--checkpoint-after-ctors`):** For single-process unit-test binaries whose static constructors are side-effect-safe across `fork()` (before threadpool/IPC startup), allow taking the COW fork point after static constructor execution so filtered test runs skip both JIT startup and static initialization.

### Acceptance Criteria
- Running a previously cold test filter twice against the same persistent zygote shows the second run executing without the cold JIT tail.
- Integration test verifying crash isolation, hotswap compatibility, and deterministic constructor semantics.

---

## FR-008: Cross-File Shared PCH Pre-Warming for First-Touch `.cc` Compiles

- **Status:** Done
- **Priority:** Medium

### Problem
`llvmvm-ctl compile` takes ~0.5–0.6s on a warm auto-preamble PCH hit, but ~4.5–5.2s on a cold PCH miss (first edit to a `.cc` file). In multi-file AI tasks, most edited `.cc` files are first-touch edits.

### Proposed Design
- Hash and share compiled PCH artifacts by canonicalized include-preamble + compiler-flag digest across sibling `.cc` files (so two files in the same component sharing a common header prefix reuse one PCH, or fall back to a longest-common-prefix shared PCH).
- Add `llvmvm-ctl prewarm-pch --out-dir <dir> <file1.cc ...>` so an agent or background task can pre-build PCHs while reading/planning edits.

### Acceptance Criteria
- First-touch `llvmvm-ctl compile` on a file sharing a prewarmed or sibling preamble drops from ~4.5s to < 1.2s.
- Integration test verifying PCH cache sharing and correctness when a header inside the preamble changes.

---

## FR-009: Zero-Link Android Native C++ / Bitcode Iteration Support

- **Status:** In Progress (`solink` `.so` support in `build-objs` landed; Android runtime/bitcode exploration open)
- **Priority:** Medium

### Problem
Android native C++ builds (`target_os = "android"`) suffer heavy shared-library linking (`libchrome.so`, test `.so`s) and APK packaging overhead on every C++ edit, and many developer workstations lack hardware KVM for fast Android emulation.

### Proposed Design
- Extend `llvmvm-ctl build-objs` / `llvmvm-index` to cleanly index Android cross-compiled LLVM bitcode `.o` targets (including `.so` `solink` link-edge discovery, not only executable `link` edges).
- Investigate running Android `x86_64` bitcode / JNI-adjacent C++ unit tests on Linux `x86_64` via a lightweight Bionic ABI compatibility shim layer (or host-linked Android-guarded builds), enabling zero-link C++ iteration for Android components.

### Acceptance Criteria
- `llvmvm-ctl build-objs` supports `solink` shared-library targets (such as Android `lib*_library.so`) cleanly with `--skip-host-generators`.
- Documented and tested prototype path for zero-link Android C++ iteration.

---

## FR-010: Zero-Config Incremental Warmset Auto-Growth (`--auto-grow-warmset`)

- **Status:** Done
- **Priority:** High

### Problem
Even with `llvmvm-ctl warmset-preload`, switching to a new test filter in a large binary still pays a cold lazy-JIT tail on the first run unless the user manually records and feeds a warmset back into the persistent zygote.

### Proposed Design
- Add `--auto-grow-warmset` (and optional `--auto-grow-min-modules=<N>`, default `25`) to `llvmvm zygote`.
- When a forked worker exits cleanly (`rc == 0`) after lazily loading `>= N` modules not yet in the zygote's warmset, pass a compact delta warmset back to the parent zygote (via a temp file or internal channel) so the zygote absorbs those modules via idempotent `preloadWarmsetData()` between forks while single-threaded.

### Acceptance Criteria
- Running an un-preloaded test filter twice against the same `--auto-grow-warmset` zygote automatically preloads its modules after run 1 so run 2 executes with near-zero lazy module loads.
- Single-threaded fork safety and zero leaked FDs preserved; integration test verifying automatic convergence.

---

## FR-011: Delegate Parent Test Launcher to Persistent Zygote

- **Status:** Done
- **Priority:** High

### Problem
Currently only `--single-process-tests` workers and eligible `--type=` child processes delegate to the persistent zygote. The parent test launcher process (e.g., `browser_tests-vm --gtest_filter=... --test-launcher-jobs=16`) still cold-boots a full VM from scratch on every invocation (~4–7s wasted before the first test worker even forks).

### Proposed Design
- When `LLVMVM_TEST_ZYGOTE_SOCK` is explicitly set (persistent zygote mode), allow the parent test launcher (and optionally `--gtest_list_tests`) to delegate to the persistent zygote as well.
- Preserve `LLVMVM_TEST_ZYGOTE_SOCK` in the forked parent launcher's environment (stripping it only for `--single-process-tests` workers and `--type=` subprocesses, or gating via an explicit depth/role check to prevent recursion) so the delegated launcher's child workers continue delegating to the same zygote.

### Acceptance Criteria
- Parent launcher invocation delegates cleanly to the running persistent zygote with zero fork recursion, cutting multi-process test suite wall time by 4–7s per run.
- Integration test verifying nested launcher -> worker -> subprocess delegation through one persistent zygote.

---

## FR-012: Parallel Pre-`main()` Warmset Preloading for Direct Launcher Boot (`chrome-vm`)

- **Status:** Done
- **Priority:** High

### Problem
Direct launcher invocations (such as `chrome-vm --enable-features=VerticalTabs`) lazily JITLink ~16k modules single-threaded on demand during startup (~55s cold headless boot), whereas `preloadWarmset()` links the same 16k modules across all CPU cores in ~14–16s.

### Proposed Design
- Support `--warmset <path>` / `--warmset-dir <dir>` (and `LLVMVM_PRELOAD_WARMSET` / `LLVMVM_PRELOAD_WARMSET_DIR`) in normal direct launcher mode (`llvmvm` auto-launcher and `llvmvm run`), invoking parallel `preloadWarmsetFiles()` before running constructors and `main()`.

### Acceptance Criteria
- Direct `chrome-vm` startup with a recorded warmset preloads in parallel across worker threads, cutting cold boot wall time significantly without affecting live `compile-and-swap` or child process launches.

---

## FR-013: Fast Interactive `-O0` Compile-and-Swap & `prewarm-pch` Presets

- **Status:** Done
- **Priority:** Medium

### Problem
Interactive UI/Views C++ files (e.g., `browser_view_tabbed_layout_impl.cc`) take ~14.3s on cold PCH and ~1.5s on warm PCH when compiled at `-O2` during `compile-and-swap`, because LLVM's `-O2` middle-end optimization pipeline dominates compile time for live UI iteration.

### Proposed Design
- Support clean interactive presets in `llvmvm-ctl prewarm-pch` (e.g., `--for-swap` matching `compile-and-swap`'s `--no-split-lto` flags and optional `--opt=0`) and verify `--opt=0` fast interactive compile-and-swap path for Views/Blink TUs.
- Add `llvmvm-ctl merge-warmsets <out.warmset> <in1.warmset> [...]` helper to deduplicate and compact multi-role warmset directories into a single canonical warmset file.

### Acceptance Criteria
- `prewarm-pch --for-swap` produces a 100% cache hit for subsequent `compile-and-swap` runs, and `--opt=0` cuts interactive UI TU compile latency cleanly without breaking hotswap ABI checks.
- `merge-warmsets` deduplicates modules/symbols deterministically with unit/integration coverage.

---

## FR-014: 2 MiB Hugepage JIT Slabs & Contiguous Metadata/String Bump Arenas

- **Status:** Done
- **Priority:** High

### Problem
Gen-1 JIT code and data already use 2 MiB per-protection `memfd` bump slabs, cutting VMAs by ~80×, but:
1. Those 2 MiB RX code slabs are still mapped on regular 4 KiB pages (~400–600 MiB of JITted Chromium code = ~100k–150k 4 KiB iTLB/page-table entries, increasing iTLB misses during execution and page-table copy cost on `fork()`).
2. Loading 16k+ modules during `preloadWarmset()` still performs tens of thousands of tiny heap allocations (`std::string`, symbol entries, transient ELF/cache buffers) fragmented across glibc's heap instead of packed COW-friendly bump arenas.

### Proposed Design
1. **2 MiB Hugepage backing for JIT slabs:** Ensure 2 MiB alignment on `VMArena` gen-1 slabs and apply `madvise(..., MADV_HUGEPAGE)` (and optional `--hugepages` / `LLVMVM_HUGEPAGES=0` toggle, gracefully falling back if kernel THP is unavailable) on RX/RO/RW slabs (or `memfd` shmem hugepages / anonymous dual-mapped hugepages where supported).
2. **Contiguous string & metadata bump arenas:** Back `SymbolRegistry` symbol strings and read-mostly per-module JIT metadata with monotonic page-aligned bump arenas (`BumpArena`) so 16k-module warmset metadata packs densely onto shared COW pages with zero per-string `malloc` overhead.
3. **Reusable thread-local scratch buffers:** Reuse per-worker scratch buffers during parallel `preloadWarmset()` / `ObjectCache` reads and ELF normalization to cut transient allocator churn.

### Acceptance Criteria
- Measurable reduction in `preloadWarmset()` latency, `browser_tests` per-test runtime / iTLB misses, or RSS under 16-way parallel execution with zero functional regressions.
- Unit/integration test covering `BumpArena` alignment/growth and hugepage slab allocation/fallback + fork COW safety.

---

## FR-015: Multi-Target `build-objs` (`--target A --target B`) with Parallel Incremental Reindex

- **Status:** Done
- **Priority:** High

### Problem
Workflows spanning multiple test suites (e.g., `components_unittests` + `browser_tests` after a `.mojom` or shared header edit) currently invoke `llvmvm-ctl build-objs` sequentially once per target. That pays full Ninja graph load + dependency scan twice and serializes overlapping shared library/IDL recompilations (`~523s` across two sequential invocations vs. `~290s` in a single combined pass).

### Proposed Design
- Allow repeating `--target <name>` (e.g., `llvmvm-ctl build-objs --out-dir out/LlvmVm --target components_unittests --target browser_tests --skip-host-generators --reindex`).
- Deduplicate and merge all target link-input sets into a **single** cached no-link/shadow Ninja wrapper (`__llvmvm_nolink_multi`) while preserving each target's own `--skip-host-generators` exclusion (never skipping any requested target itself).
- With `--reindex`, run incremental `llvmvm-index` for each requested target concurrently (or sequentially if `-j 1`), reporting per-target and total timings cleanly in `--json`.

### Acceptance Criteria
- Passing two `--target` flags builds the union of both targets' link inputs in a single Ninja invocation with zero native links of either target, caches cleanly in `.llvmvm_nolink_cache/`, and reindexes both manifests cleanly.
- Integration test in `m1_build_objs.py` verifying multi-target dedup, shadow caching, `--skip-host-generators`, and multi-manifest `--reindex`.

---

## FR-016: Post-Link `-O2` Tiered `ObjectCache`, `prewarm-cache`, & Trampoline Spare Stubs

- **Status:** Done
- **Priority:** High

### Problem
1. ThinLTO bitcode `.o` files stop after the pre-link IR pipeline (omitting loop vectorization, SLP, and main unrolling), and `llvmvm` currently runs only `-O1` or `-O0` backend codegen without post-link IR optimization. Additionally, newly edited modules and newly created build directories fall back to `-O0` (`FastISel`) and are never upgraded.
2. On forked test workers, allocating the first new trampoline slot copies both committed trampoline buffers (~14 MiB of private pages per child) even when only a handful of lazy slots are needed.

### Proposed Design
1. **Optimized cache tier (`2-postlink-v1`):** Run LLVM's `ThinLTOPostLink` `-O2` module optimization pipeline (after `LowerLTOIntrinsicsPass` and before `HotswapRewritePass`, extracting inlining metadata post-opt) followed by `-O2` backend codegen. Keep `kObjectCacheAbiSalt` unchanged so existing cache entries remain valid.
2. **Tiered cache lookup:** Resolve `ObjectCache` keys in priority order `2-postlink-v1 → O1 → O0` (both in lookup and `isCompiled()`), while cold cache misses and live hotswaps still compile fast at `-O0` (`FastISel`). Expose per-tier hit/compile telemetry in preload logs and `status`.
3. **Offline resumable prewarm CLI:** Add `llvmvm prewarm-cache --opt=2 <manifest> [--warmset <ws> ...] [-j N] [--limit N]` to pre-populate optimized cache entries across all cores (resumable, skipping existing entries).
4. **Pre-emitted spare trampoline stubs:** Have the zygote pre-emit a pool of spare stubs (e.g., 64k primary + 64k lazy stubs) before `fork()` so forked children consume pre-written stubs without triggering a full fork-private dual-map copy until the spare pool is exhausted.

### Acceptance Criteria
- Tier lookup priority (`opt2 → opt1 → opt0`), resumable `prewarm-cache`, edited-module `-O0` fallback + upgrade, exceptions/TLS/vtables, and hotswap of an optimized module all pass unit/integration tests.
- Forked children allocating small numbers of new lazy slots do not trigger the full trampoline buffer COW copy.

---

## FR-017: Demand-Compiled Stale Objects (`build-objs --lazy-dirty`) & Fast Shadow/GTest Pruning

- **Status:** Done
- **Priority:** High

### Problem
1. Editing a widely-included header or IDL file dirties hundreds of `.o` files across a large binary, even when a targeted test run only executes 10–15% of them. Because `llvmvm` performs no static link, compiling unexecuted reverse-dependency `.o` files wastes most of the header/IDL build wall time.
2. `--gtest_list_tests` currently disables selective test-constructor pruning, executing `.init_array` across all test object files even when paired with a targeted `--gtest_filter`.
3. Warm `build-objs --skip-host-generators` shadow cache hits still spend ~2.7s re-statting thousands of `subninja` files and scanning directory trees instead of `<50 ms`.

### Proposed Design
1. **Two-phase `build-objs --lazy-dirty --warmset <ws> [--warmset-dir <dir>]`:**
   - **Phase 1 (Eager Codegen):** Run a Ninja dry-run to find all dirty non-object codegen/data outputs (generated headers, IDL bindings, `.pcm`, `.pak`, `inputdeps`) and build them eagerly so all generated files are 100% up to date.
   - **Phase 2 (Hot vs. Lazy Split):** Re-run Ninja dry-run post-`restat` to collect dirty `.o` targets. Compile only `D_hot = D_dirty ∩ (warmset ∪ generated_cc_objs ∪ directly_edited_objs ∪ non_thin_archive_members)` (plus parallel incremental `llvmvm-index`), and atomically record remaining `D_lazy = D_dirty \ D_hot` into `.llvmvm_dirty_objs.tsv` (with `dirty_since_ns`). Full `build-objs` clears `.llvmvm_dirty_objs.tsv`.
2. **ABI-sound VM demand-compile hook (`DemandCompiler`):**
   - When `JITEngine` lazily loads a module present in `.llvmvm_dirty_objs.tsv` whose overlay/base `.o` is older than `dirty_since_ns` (or encounters an unresolved symbol matching a `D_lazy` module), compile it on-demand into `LLVMVM_OBJ_OVERLAY_DIR` (proxied via `demand_compile` RPC to the unsandboxed zygote/control server when running inside a sandboxed child) before JITLinking it.
   - Guarantees zero stale ABI-affected code can ever execute while skipping compilation of unexecuted reverse dependencies.
3. **`--gtest_list_tests` filter ctor pruning:** Apply positive `--gtest_filter` (or `LLVMVM_GTEST_FILTER_HINT`) ctor pruning during `--gtest_list_tests` runs.
4. **Sub-50ms FR-006a shadow cache hits:** Validate root build manifests (`build.ninja` / `toolchain.ninja`) cleanly and scope existing-executable scans so cache hits take `<50 ms`.

### Acceptance Criteria
- Editing a shared header with `--lazy-dirty` compiles only hot/generated `.o`s upfront, defers cold `.o`s, and automatically demand-compiles a deferred `.o` if a test actually executes it (verified with ABI/behavior change assertions, including sandboxed RPC path).
- `--gtest_list_tests --gtest_filter=...` prunes unrelated test ctors cleanly.
- Warm `build-objs --skip-host-generators` shadow cache hit drops below `50 ms`.

---

## FR-018: `MAP_SHARED` Descendant Warmset Learning, Compact Warmsets, Worker Profiling & Fast Stale Sweep

- **Status:** Done
- **Priority:** High

### Problem
1. Exit-based multi-role warmset recording (`LLVMVM_RECORD_WARMSET_DIR`) misses grandchild processes (e.g., GPU/renderer processes forked from an inner zygote that terminate via `_exit()` or signals) and emits every preloaded trampoline binding (`~455k` `S` lines = ~53 MiB per process), causing gigabytes of exit I/O contention under parallel test suites.
2. `LLVMVM_PROFILE=1` only dumps counters in `~JITEngine()`, which forked test workers skip when calling `_exit()`, leaving child-process JIT/startup latency opaque.
3. `--hotswap-on-stale` scans all 16k+ preloaded `.o` files on every incoming fork request, causing ~1–2M `stat()` syscalls during parallel multi-process test waves.

### Proposed Design
1. **Compact warmset export:** Export only on-demand resolved `S` lines (omitting already-preloaded module bindings that `preloadWarmset` automatically upgrades), shrinking per-process warmsets from ~53 MiB to a few hundred KiB and making `merge-warmsets` sub-second.
2. **Lock-free `MAP_SHARED` descendant module learning (`--learn-descendants`):** Allocate a tiny anonymous `MAP_SHARED` bitset (~12 KiB for 100k manifest module IDs) per delegated root before `fork()`. Every descendant (including inner-forked grandchildren that `_exit`) atomically ORs its manifest module ID on `ModLoadState::Loaded` with zero FDs, zero threads, and zero exit-hook dependence. On worker reap, the zygote absorbs `(bits & ~baseline)` between requests.
3. **Per-worker `_exit` profile snapshots (`LLVMVM_PROFILE=1`):** Emit compact per-request `pid/ppid/role` timing & JIT delta snapshots (accept, stale sweep, fork, ctor materialize/execute, guest main, lazy BC/cache hits/misses by tier) before worker `_exit()`.
4. **Fast stale-check sweep:** Avoid redundant full-manifest `stat()` sweeps across back-to-back child requests inside an active test wave (e.g., checking overlay directory `mtime` / explicit debounce window while active workers are in flight, always performing an exact check on fresh idle requests or explicit RPCs).

### Acceptance Criteria
- Grandchild process loading a unique module and exiting via `_exit()` is learned by the persistent zygote so the next run loads it with zero lazy materialization.
- Multi-process warmset recording produces compact files and merges cleanly in `<1s`.
- `LLVMVM_PROFILE=1` prints per-worker timing and JIT delta breakdowns for forked test workers.
- Integration tests covering descendant bitset learning, compact warmset export, and fast stale sweep correctness (never missing an edit between runs).

---

## FR-019: Persistent Learned Warmset Save (`--save-warmset`) & Ninja Escaping / Log-Truncation Guards

- **Status:** Done
- **Priority:** High

### Problem
1. `--learn-descendants` / `--auto-grow-warmset` currently updates only the resident zygote in memory, so restarting a zygote requires repeating the learning runs (~45s on large multi-process binaries) instead of booting directly into the learned multi-role warmset.
2. Large real-world build graphs can contain file paths with spaces or Ninja metacharacters (`$`, `:`) and truncated `.ninja_log` files; `build-objs --lazy-dirty` must escape paths in generated phony wrappers and fail closed when `.ninja_log` is truncated (`>100` `command line not found in log` lines) rather than cascading across tens of thousands of clean targets.

### Proposed Design
1. Add `--save-warmset <path>` to `llvmvm zygote`: whenever descendant or auto-grow absorption adds new modules, atomically write (`tmp.<pid>` + `rename`) the merged compact `LLVMWS01` warmset (excluding test-registration files) to `<path>` (safely supporting `--save-warmset` pointing to the same path as `--warmset`).
2. Escape `$`, spaces, and `:` via `escapeNinjaPath()` in all generated `subninja` and phony wrapper lines in `build-objs`, and add a fail-closed `.ninja_log` truncation guard (`>100` missing-log explain lines) in `--lazy-dirty`.

### Acceptance Criteria
- Fresh zygote booted with a warmset saved by `--save-warmset` executes the first request with `bc=0` lazy loads.
- `m1_build_objs.py` verifies space-in-path Phase 1 and Phase 2 targets under `--lazy-dirty`.

---

## FR-020: Template-Safe `MetadataStore` ABI Validation & Fast `--opt=0`/`-O1` Hotswap Compatibility

- **Status:** Done
- **Priority:** High

### Problem
Compiling a single `.cc` edit at `--opt=0` for fast iterative hotswapping currently hits two false rejections on large C++ template-heavy codebases (forcing expensive cold fallbacks):
1. **LLVM IR struct-name suffix collisions (`metadata_store.cpp`):** Clang emits distinct instantiations of a C++ class template under numbered LLVM IR struct names (`%class.Foo`, `%class.Foo.1`, `%class.Foo.2`). When `-O0` vs `-O2` emits instantiations in a different order and suffix stripping collapses them onto one base name (`Foo`), `MetadataStore::diff()` compares two unrelated template instantiations (e.g. `24 bytes` vs `8 bytes`) and falsely rejects an identical-ABI edit as a breaking `struct_layout` change.
2. **Unreferenced abstract-base `_ZTV` vtable symbols under `--opt=0`:** At `-O2`, Clang devirtualizes/elides constructor vtable stores to abstract base classes, so those `_ZTV` symbols never appear in the baseline bitcode manifest. Compiling a swap candidate at `--opt=0` can re-emit external references to those abstract-base `_ZTV` symbols, causing ORC `Symbols not found` during live hotswap.

### Proposed Design
1. **Disambiguate LLVM template-instantiation struct suffixes in `MetadataStore`:** Track full candidate struct layout sets (or preserve per-instantiation identity / skip cross-instantiation collisions when a base type name maps to multiple distinct struct layouts within the same module, while still catching genuine layout changes on unique non-colliding types and globals/vtables).
2. **Handle abstract-base `_ZTV` refs on `--opt=0` swaps (and evaluate `--opt=1` fast compile):** Audit why `--opt=0` references missing `_ZTV` symbols from uninlined base constructors; either provide a safe swap-time resolution/stub path (or dead-store DCE / lightweight IR pass before codegen in `compileModuleForSwap` when `swap_opt == 0`) or default fast compiles cleanly so live hotswap succeeds 100% reliably across template-heavy modules.

### Acceptance Criteria
- Hotswapping an `-O0`-compiled candidate over an `-O2`-compiled baseline module containing multiple distinct template instantiations of the same base class name succeeds without false `struct_layout` ABI rejection (while real struct field/size edits are still caught!).
- Hotswapping an `-O0`-compiled candidate with an abstract base class constructor whose `-O2` baseline elided the abstract `_ZTV` symbol succeeds cleanly in an integration test.

---

## FR-021: Eager Build-Overlapped Warmset Preload (`--exclude-dirty`)

- **Status:** Done
- **Priority:** High

### Problem
After an ABI-breaking header or IDL edit, distributed builds fan out compilation across remote workers for 40–200s while local CPU cores sit mostly idle, and then the developer/agent pays another 20–53s serially waiting for test zygotes or direct launchers to boot and preload ~22k modules — even though ~99% of those warmset modules are completely untouched by the edit.

### Proposed Design
1. **Exclude-dirty preloading (`--exclude-dirty <tsv_path>`):** Allow `llvmvm zygote` and direct launcher warmset preload (`--warmset`) to skip any module listed in a dirty-objects file (generated in `<0.5s` from a dry-run before the distributed build starts), preloading the untouched `warmset \ D_dirty` (~99% of modules) on idle local cores (optionally with bounded concurrency / low priority via `--preload-threads <N>`) **in parallel** with the remote build.
2. **Post-build incremental top-up:** As soon as the build finishes and reindexes, invoke `llvmvm-ctl warmset-preload` (FR-007a) on just the freshly built `D_dirty ∩ warmset` subset (~1% of modules, `<1s`) and begin running tests or entering `main()` with zero stale ABI/vtable state.
3. **Optional pre-`main()` wait barrier for direct launchers (`--wait-ready-rpc`):** Let direct interactive apps preload `warmset \ D_dirty` eagerly during the build and pause right before static constructors/`main()` until signaled by `build-objs`, hiding ~15–20s of cold boot behind the build.

### Acceptance Criteria
- Starting a zygote with `--exclude-dirty <file>` skips loading listed dirty modules during initial preload, then cleanly loads their freshly rebuilt versions via `warmset-preload` / lazy resolution after the build completes with zero stale ABI usage.
- Integration test verifying overlapping preload + header ABI change produces updated struct/behavior results with zero restart.

---

## FR-022: `.ninja_log` Preservation, Live `save_warmset` RPC, & Unchanged RO-Constant Identity Preservation

- **Status:** Done
- **Priority:** High

### Problem
Three practical workflow gaps surfaced during iterative multi-process and live-GUI runs:
1. **Partial-graph `.ninja_log` truncation with custom `--build-cmd`:** Some external Ninja-compatible build runners invoked via `llvmvm-ctl build-objs --build-cmd` rewrite `<out-dir>/.ninja_log` to contain only the targets built in a partial incremental pass (e.g., `D_hot` under `--lazy-dirty`), stripping historical command-hash records for untouched targets and tripping the `.ninja_log` truncation guard on subsequent `--lazy-dirty` / `--write-dirty-list` runs.
2. **Incomplete warmset capture for signal-terminated interactive processes:** `saveWarmsetFile()` currently runs only after normal `runMain()` return. Long-lived interactive GUI applications terminated via `SIGTERM` or `_exit()` skip the shutdown hook, failing to record the full loaded module set (~16k+ modules) for FR-012 fast parallel cold-boot preloading.
3. **Cross-TU pointer identity for unchanged external read-only constants during hotswap:** Non-`unnamed_addr` external `const` globals (such as pointer-keyed registry tags, user-data keys, or type-erased callable policy tables) are currently re-allocated on every hotswap even when their bytes did not change, which can break pointer-equality lookups across translation units while still needing fresh versioning when their contents actually change.

### Proposed Design
1. **Atomic `.ninja_log` merge in `build-objs`:** Before invoking a custom `--build-cmd`, snapshot existing `<out-dir>/.ninja_log` entries (`output -> line`). After `--build-cmd` completes, if `.ninja_log` shrank, merge the newly written entries on top of the preserved snapshot and rewrite `.ninja_log` atomically.
2. **Live `save_warmset` ControlServer RPC & CLI:** Wire a `save_warmset` JSON-RPC handler in `ControlServer` / `LLVMVM::makeControlServer()` calling thread-safe `JITEngine::exportWarmset()` atomically (available to both live direct-launch processes and persistent zygotes), and add `llvmvm-ctl save-warmset <pid> <path> [--min-modules N] [--json]`.
3. **Live-`memcmp` RO-constant preservation (zero `.meta` / cache-salt bump):** In `extractModuleMetadata`, capture optional in-memory bytes for non-local, non-`unnamed_addr`, pointer-free `isConstant()` globals `<= 4 KiB` (kept in memory only, not serialized to `.meta`). In `MetadataStore::collectPreservedGlobals`, preserve `live.canonical_addr` iff `live.canonical_addr != nullptr && cand.size_bytes == live.size_bytes && std::memcmp(live.canonical_addr, cand_bytes, size) == 0`, preserving pointer identity when unchanged while still versioning edited constants immediately.

### Acceptance Criteria
- Running `build-objs --build-cmd` with a runner that truncates `.ninja_log` preserves prior entries atomically so subsequent `--lazy-dirty` dry-runs succeed cleanly.
- `llvmvm-ctl save-warmset <pid> <path>` captures a live running process's loaded modules atomically without terminating it.
- Hotswapping a module with an unchanged external non-`unnamed_addr` `const` global preserves its address (`&kConst`), while editing the constant's value versions it and returns the updated value.

---

## FR-023: Pluggable `--explain-cmd` Dry-Run, Phase 1 `restat`, Fast Cold-TU Compile, & Pruned Parameterized-Suite Safety

- **Status:** Done
- **Priority:** High

### Problem
Four concrete gaps blocked full activation of FR-017 (`--lazy-dirty`) and FR-021 (`--exclude-dirty`) on alternative Ninja-compatible build runners and slowed first-touch compiles:
1. **Alternative build runners without `.ninja_log`:** `build-objs --lazy-dirty` and `--write-dirty-list` currently invoke `ninja -n -d explain` directly, which requires a populated `.ninja_log` with Ninja command hashes. Runners that track build state in their own database instead of writing `.ninja_log` leave `.ninja_log` empty (15 bytes), forcing `--lazy-dirty` and `--write-dirty-list` to bail out and compile every cold reverse-dependency object file (e.g. ~16k objects instead of ~100 hot objects) and skip overlapped warmset preloading.
2. **Codegen `restat` preservation across Phase 1:** When a codegen step (such as IDL binding generation) runs under a runner whose cache-hit path updates output timestamps even when generated bytes are unchanged, Phase 2 sees thousands of falsely dirty downstream objects. Additionally, Phase 1 eager codegen should not eagerly rebuild archive/static-library outputs (`.a`, `.rlib`) whose compiled members belong to Phase 2 / lazy demand compilation.
3. **Slow first-touch compile on massive header preambles:** On a PCH cache miss for a header-heavy translation unit (whose serialized PCH can exceed `300 MiB`), `llvmvm-ctl compile` currently pays both full `-emit-pch` + `-fpch-instantiate-templates` serialization to disk and a second invocation reading the PCH back (~40s on a single TU). Offering a `--pch-mode=auto|off|lazy` (or avoiding eager giant-PCH emission on first-touch compiles) keeps first-touch latency fast while preserving sub-second warm PCH hits for repeated edits and `prewarm-pch`.
4. **False `UninstantiatedParameterizedTestSuite` under selective test-ctor pruning:** When FR-018 prunes unrelated `*_unittest.o` constructors during `--gtest_list_tests --gtest_filter=...`, a parameterized `TEST_P` suite whose `INSTANTIATE_TEST_SUITE_P` lives in a pruned object file can trigger GoogleTest's `UninstantiatedParameterizedTestSuite` check under multi-process test launchers even though the suite does not match the active `--gtest_filter`.

### Proposed Design
1. **FR-023a — Pluggable dry-run/explain command (`--explain-cmd` / `LLVMVM_EXPLAIN_CMD`):** Add `--explain-cmd <cmd>` to `build-objs` with `{out_dir}`, `{ninja_file}`, `{targets}`, and `{explain_file}` placeholders. Parse both standard `ninja explain:` lines and generic runner explain-log lines (`output <path> ...`, `deps for <path> ...`, plus dry-run stdout step lines when present), reading `{explain_file}` when populated. Also add a lightweight content-hash `restat` guard around Phase 1 (snapshot `(size, hash, mtime)` of dirty non-object outputs before Phase 1 and restore prior `mtime` if bytes are unchanged) and keep static/archive library outputs (`.a`, `.rlib`) out of Phase 1 eager codegen unless explicitly required by a non-object step.
2. **FR-023b — Fast cold-TU compile (`--pch-mode` / `--no-pch`):** Support `--pch-mode=auto|off|on|lazy` (plus `--no-pch` alias) in `llvmvm-ctl compile`: `off` compiles directly without emitting a PCH; `lazy` records a lightweight miss marker and emits the PCH on the 2nd compile (or uses an existing PCH from `prewarm-pch` immediately), so one-off first-touch edits avoid writing a 300+ MiB PCH to disk while repeated edits and prewarmed TUs keep sub-second warm PCH hits.
3. **FR-023c — Pruned parameterized-suite safety:** In `vm.cpp` / `ControlServer`, when selective test-ctor pruning is active during `--gtest_list_tests` (or multi-process test listing), avoid pruning `INSTANTIATE_TEST_SUITE_P` modules paired with loaded `TEST_P` suites (or suppress/filter unmatching `GoogleTestVerification.UninstantiatedParameterizedTestSuite*` cleanly when pruning is active) so filtered multi-process runs pass without disabling selective ctor pruning.

### Acceptance Criteria
- `build-objs --lazy-dirty --explain-cmd ...` works when `.ninja_log` is absent/empty, accurately splitting Phase 1 codegen vs Phase 2 `D_hot`/`D_lazy`, writing `.llvmvm_dirty_objs.tsv`, and populating `--write-dirty-list` for FR-021 overlapped preload.
- Phase 1 `restat` preserves prior `mtime` when a generated file's bytes are unchanged.
- `llvmvm-ctl compile --pch-mode=lazy` compiles a cold TU directly without writing a PCH on touch 1, emits+uses the PCH on touch 2, and immediately hits an existing `prewarm-pch` artifact on touch 1.
- Integration test verifying filtered `--gtest_list_tests` with a split `TEST_P` / `INSTANTIATE_TEST_SUITE_P` pair does not report a false uninstantiated suite when pruned.

---

## FR-024: Zero-Poison FR-021 Dirty-Fence Preload & Sub-Second `build-objs` Lazy Split

- **Status:** Done
- **Priority:** High

### Problem
Two bottlenecks surfaced when enabling FR-017 (`--lazy-dirty`) + FR-021 (`--exclude-dirty`) end-to-end on a 100k-module Chromium build (even though actual incremental `build_ms` plunged `122.14s → 16.97s`, `7.2×` faster!):
1. **ORC symbol poisoning & stderr flood under `--exclude-dirty`:** During fenced warmset preload (`~500–1,100` dirty modules), `~27` non-function data symbols (`kJavaScriptScheme`, `linkonce_odr` template constants/vtables) whose transitive closure reached a dirty module entered `ManifestDefGenerator::tryToGenerate()` and returned an ORC `Error` (`module excluded by dirty fence`). ORC permanently failed/poisoned those symbols inside `llvmvm.guest`, cascading into `74,502` `Failed to materialize symbols` errors (`94–133 MiB` of stderr logs) and timing out `warmset-preload --reload-manifest`.
2. **Slow `lazy_split_ms` (`48.67s`) and `lazy_phase1_ms` (`32.45s`) in `build-objs`:** Splitting `702` dirty objects into `292` hot + `410` lazy took `48.67s` (nearly `3×` longer than the actual `16.97s` build!), and the 1-iteration Phase 1 dry-run took `32.45s` even with `1` codegen target (`restat_unchanged_targets=1`).

### Proposed Design
1. **FR-024a — Poison-free dirty-fence preload (`src/jit/jit_engine.cpp`):** Ensure **no** fenced or transitively-fenced module (or any module referencing a non-function symbol owned by a fenced/deferred module) is ever added to ORC's `llvmvm.guest` `JITDylib` or queried via `ManifestDefGenerator` while the dirty fence is active. Compute the complete pre-preload safe set (via exact non-function dep BFS over the manifest / object-cache metadata + `ObjectCache` relocation/import records, or when a symbol hits the fence inside `preloadWarmset`, skip its entire owning module cleanly *before* `define()` without poisoning `JITDylib` symbols and suppress repeated `skipped` stderr floods behind a single summary line). Also fix the leak where `url::kJavaScriptScheme` / `ArrayValidateParamsHolder::kInstance` or a `materialize` batch returned an ORC error for a fenced module instead of deferring cleanly before `JITDylib::define()`.
2. **FR-024b — Sub-second `lazy_split_ms` & fast `lazy_phase1_ms` (`src/tools/llvmvm_ctl_main.cpp`):** Profile/eliminate the `48.67s` bottleneck in `lazy_split_ms` (e.g. avoid repeatedly scanning/re-parsing `build.ninja` or shelling out `ninja -t query` / `ar` per dirty object, and cache non-thin archive lists in `.llvmvm_nolink_cache/<key>/` alongside `meta.json` so warm split runs in `<500 ms`!). Also inspect `lazy_phase1_ms` (`32.45s` for 1 target) — expose per-substep timings (`explain1_ms`, `p1_build_ms`, `explain2_ms`, `split_archive_ms`, `split_source_ms`) in `--json` and avoid any redundant explain pass when Phase 1 runs 0 steps or all outputs are `restat`-unchanged!

### Acceptance Criteria
- Booting a zygote with `--exclude-dirty` on a header edit affecting hundreds of modules logs **zero** ORC `Failed to materialize symbols` errors and completes `warmset-preload --reload-manifest` cleanly with all deferred modules loaded once the fence drops.
- `lazy_split_ms` on 700+ dirty objects drops from `48.67s` to `<1.0s`, with per-substep breakdown reported in `build-objs --json`.

---

## FR-025: Deprioritize Test Objects in Weak/COMDAT Indexing & Fast Incremental `llvmvm-index`

- **Status:** Done
- **Priority:** High

### Problem
1. **Test objects winning shared `WeakODR`/`LinkOnceODR` COMDAT symbols in `llvmvm-index`:** In large test binaries, test-registration objects (`*_browsertest.o`, `*_unittest.o`, `*_test.o`) often appear first in linker command-line order before production library archives. Because `llvmvm-index` breaks weak/COMDAT ties strictly by first appearance, cold unrelated test objects become the canonical manifest owners of widely-used standard-library and shared-component COMDATs (such as `std::piecewise_construct` or `Config::Get()`). Under FR-017 (`--lazy-dirty`) this forces accidental `20s+` demand-compiles of unrelated cold test objects, and under FR-021 (`--exclude-dirty`) a single dirty test object causes thousands of clean production modules to defer during overlapped preload.
2. **Incremental `llvmvm-index` latency (`8–11s` for ~290 changed objects):** After `build-objs --lazy-dirty` finishes compiling `~290` hot objects in `~17s`, incremental `llvmvm-index --reindex` takes `8–11s` across two 100k-module manifests (likely serial `stat()`/manifest rewrite overhead).

### Proposed Design
1. **FR-025a — Production-preferred weak/COMDAT winner selection (`llvmvm-index`):** Share a canonical `isTestRegistrationPath()` helper (matching `*_unittest`, `*_browsertest`, `*_test`, `*_tests`, `*_datatest`, `*_apitest`, `*_interactive_uitest`, `*_perftest`, `*_pixeltest`, excluding `*_fuzztest` and hyphenated `*-test` runtime helpers). During manifest symbol resolution, **strong** definitions still follow strict link order; when resolving ties among `Weak`/`WeakODR`/`LinkOnceODR`/`Common` definitions, strictly prefer a non-test object over a test-registration object (preserving first-seen link order within each tier). Test-only weak symbols with no non-test definition continue to resolve to their test object cleanly.
2. **FR-025b — Parallel/fast incremental reindex:** Audit `llvmvm-index` incremental reindex path (parallelize `stat()` checks / binary serialization / avoid unnecessary string-table copies or full-file re-reads when `<1%` of objects changed) targeting `<2s` for ~300 changed objects.

### Acceptance Criteria
- When a `*_unittest.o` appears before `prod.o` in link order and both define the same `weak_odr`/`linkonce_odr` symbol, `llvmvm-index` assigns canonical ownership to `prod.o` (while strong definitions still honor strict link order, and test-only weak symbols stay in `*_unittest.o`).
- Incremental `llvmvm-index` after touching a single object in a multi-object manifest updates cleanly with production-preferred weak ownership preserved and measurable reindex speedup.

---

## FR-026: Distributed-Build Lazy Split Threshold (`--lazy-threshold`)

- **Status:** Done
- **Priority:** High

### Problem
Under `--lazy-dirty` paired with a high-concurrency distributed build runner, compiling `300–700` dirty objects in parallel remotely takes only `~8–12s`, whereas deferring `240–410` of them into `D_lazy` causes `DemandCompiler` to compile missed test/helper objects **serially on the local host** (`5–39s` per file, totaling `178–250s`). Deferring objects to `D_lazy` only pays off when the dirty object count is large enough to exceed the distributed runner's fast-fanout regime (e.g. `> 1,500` dirty objects), while keeping Phase 1 `restat` and FR-021 `--exclude-dirty` overlapped preload active regardless of count.

### Proposed Design
Add `--lazy-threshold <N>` (and `LLVMVM_LAZY_THRESHOLD` env var, default `0` = always split) to `llvmvm-ctl build-objs --lazy-dirty`. When `dirty_objs.size() <= N`, promote all dirty objects into `D_hot` so the build runner compiles them eagerly in parallel (clearing `.llvmvm_dirty_objs.tsv` and reporting `lazy_threshold_promoted: true` in `--json`), while still preserving fixed-point Phase 1 `restat`, `--phase1-only --write-dirty-list` / `--input-dirty-list`, and FR-021 `--exclude-dirty` overlapped warmset preloading.

### Acceptance Criteria
- With `--lazy-threshold 100` and `10` dirty objects, all `10` are promoted to `D_hot` (`lazy_objs == 0`, `lazy_threshold_promoted == true`, `.llvmvm_dirty_objs.tsv` cleared).
- With `--lazy-threshold 2` and `10` dirty objects, normal hot/lazy split applies (`lazy_objs > 0`, `lazy_threshold_promoted == false`).

---

## FR-027: `--gtest_flagfile=` Support for Selective Test-Ctor Pruning

- **Status:** Done
- **Priority:** High

### Problem
Multi-process test launchers (e.g. `--test-launcher-jobs=16` on large unit-test suites) often pass `--gtest_filter=...` inside a temporary `--gtest_flagfile=<path>` file rather than directly on the worker command line. Because `vm.cpp` does not read `--gtest_flagfile=<path>` when extracting the active `--gtest_filter`, selective test-ctor pruning falls back to unpruned mode for parallel worker shards, forcing single-process execution (`--test-launcher-jobs=1`).

### Proposed Design
When extracting `--gtest_filter` from guest `argv` in `src/vm/vm.cpp` (and forwarding filter hints in `src/tools/llvmvm_main.cpp` / zygote dispatch if applicable), also expand `--gtest_flagfile=<path>` (reading lines cleanly, trimming `\r\n`, ignoring empty lines) to find `--gtest_filter=...` (honoring last-flag-wins semantics against direct `--gtest_filter` args). Keep zero file-leak / safe error handling (if unreadable, ignore gracefully).

### Acceptance Criteria
- Passing `--gtest_flagfile=/tmp/flags.txt` containing `--gtest_filter=FooTest.*` triggers the same selective test-ctor pruning as passing `--gtest_filter=FooTest.*` directly (verified in `m3_gtest_ctor_prune.py`).

---

## FR-028: Preserve Pointer Identity for Internal & Pointer-Containing Read-Only Globals

- **Status:** Open
- **Priority:** Medium

### Problem
Address-keyed read-only descriptors defined with internal linkage (for example, anonymous-namespace property-key structs referenced by a companion `constexpr const Key* kKey = &kKeyValue`, containing a string-literal label pointer and a function-pointer deallocator) receive a fresh address on every live hotswap:
1. Metadata extraction skips all `hasLocalLinkage() && isConstant()` globals.
2. The hotswap rewrite pass promotes only local *mutable* globals to module-scoped canonical names, versioning local read-only globals to `__llvmvm_const_v<gen>_...` at generation `>= 2`.
3. FR-022c's constant-preservation check rejects both `hasLocalLinkage()` and `typeContainsPointer()`.

Unswapped callers or existing heap objects holding a gen-1 descriptor pointer then miss pointer-identity map lookups executed from the swapped module.

### Proposed Design
1. **Strict eligibility:** Accept only `isConstant() && !isThreadLocal() && hasInitializer() && !hasAtLeastLocalUnnamedAddr() && !hasSection()` globals with `0 < size_bytes <= 4096`, excluding literal pools and bulk tables (`.str*`, `__const.*`, `switch.table.*`, `reltable.*`, `__profc_*`, `__profd_*`, `DW.ref.*`, empty names). Only address-significant named constants qualify (typically 0–5 per TU).
2. **Gen-1 tracking & promotion:** Register eligible local read-only globals under `makeLocalCanonicalName(module_id, name)` and promote them at gen 1 (gated initially behind `--preserve-ro-identity` / `LLVMVM_PRESERVE_RO_IDENTITY=1` with a dedicated object-cache salt bit so existing caches are not invalidated unexpectedly).
3. **Transient structural initializer check (zero `.meta` format bump):** Attach transient in-memory `ConstReloc` records (`offset`, `addend`, `kind` in `{Func, Global, CString}`, `target`) cleared after module registration:
   - Strip zero-offset GEPs/bitcasts; treat null pointers as zero bytes.
   - `Func`: verify the live `uintptr_t` at `live.canonical_addr + offset` matches the function's stable trampoline/canonical address.
   - `Global`: resolve intra-module chains via fixed-point iteration in `collectPreservedGlobals()`, verifying `live_ptr == target_addr + addend`.
   - `CString`: for pointers to local `unnamed_addr` null-terminated byte arrays (`<= 512 B`), verify the live pointer is inside a known JIT-mapped `.rodata` range and `memcmp` matches the expected bytes (tolerating `.str.N` renumbering while rejecting edited text).
   - Scalar bytes outside reloc slots must match via `memcmp` (with `size_bytes` and `cand.alignment <= live.alignment` checks). Any mismatch versions the global fresh so edited constants take effect immediately.

### Acceptance Criteria
- An anonymous-namespace descriptor struct `{nullptr, "kKey", false, &Deallocator}` plus companion pointer `kKey` stored in a pointer-keyed map before swap keeps its exact pointer identity after swap, and invoking its deallocator dispatches through the trampoline to gen-2 code.
- Editing `"kKey"` → `"kKey2"`, editing a scalar field, or editing a normal `static const char*` forces fresh allocation so the new value is visible immediately.
- `.str.*` literals still version fresh with no metadata bloat.

---

## FR-029: Filter-Aware Lazy Test-Object Promotion (`--hot-gtest-filter` / `--hot-pattern`)

- **Status:** Open
- **Priority:** High

### Problem
Under `build-objs --lazy-dirty` with `--lazy-threshold N`, promoting all dirty objects when `dirty_objs.size() <= N` also compiles unrelated dirty test-registration objects (`*_browsertest.o`, `*_unittest.o`, `*_test.o`) that often sit behind heavy `inputdeps` edges and dominate the critical path (`+30s+` in large multi-suite test binaries). Conversely, lowering `--lazy-threshold` below the dirty count defers the *target* test objects too (because warmsets exclude test-registration objects to avoid running unrelated test constructors), triggering slow serial local `DemandCompiler` builds.

### Proposed Design
Add repeatable `--hot-gtest-filter <filter>` and `--hot-pattern <glob>` flags (plus `LLVMVM_HOT_GTEST_FILTER` and `LLVMVM_HOT_PATTERN` env vars) to `llvmvm-ctl build-objs --lazy-dirty`:
1. Reuse the shared test-path classifier (`isTestRegistrationPath()`) and gtest filter stem/glob matching helper (`deriveTestFileStem()` / glob matcher) in `src/util/` so filter behavior matches the runtime test-ctor pruner.
2. During `D_hot` / `D_lazy` partitioning:
   - Any dirty object matching `--hot-pattern` (matched against relative object path or basename) is promoted to `D_hot`.
   - Any dirty test-registration object (`isTestRegistrationPath(obj)`) matching `--hot-gtest-filter` (honoring positive `:`-separated patterns and optional `-` exclusions) is promoted to `D_hot`.
   - When `--hot-gtest-filter` is provided, apply `--lazy-threshold N` to **non-test-registration** dirty objects (`non_test_dirty.size() <= N` promotes all non-test dirty objects — including shared test-harness/support objects — into `D_hot`), while keeping unmatched dirty test-registration objects deferred in `D_lazy` (recorded in `.llvmvm_dirty_objs.tsv` for on-demand compilation if ever referenced).
   - When `--hot-gtest-filter` is omitted, preserve exact FR-026 semantics (`dirty_objs.size() <= N` promotes all dirty objects).
3. Emit `hot_filter_promoted` and `deferred_test_objs` counts in `--json` output (and keep `.llvmvm_dirty_objs.tsv` populated whenever `D_lazy` is non-empty).

### Acceptance Criteria
- With `--lazy-threshold 100 --hot-gtest-filter 'AlphaTest.*'` and dirty objects `{prod.o, harness.o, alpha_unittest.o, beta_browsertest.o, gamma_test.o}`, `prod.o`, `harness.o`, and `alpha_unittest.o` are promoted to `D_hot`, while `beta_browsertest.o` and `gamma_test.o` remain in `D_lazy` and appear in `.llvmvm_dirty_objs.tsv`.
- With `--hot-gtest-filter` omitted, existing FR-026 threshold behavior is unchanged.
- Works identically with `--phase1-only` / `--input-dirty-list` round-trips and `--hot-pattern`.
