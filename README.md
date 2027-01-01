# llvmvm

`llvmvm` is a tiered LLVM IR / bitcode virtual machine for Linux x86_64 with rich metadata retention and live C/C++ hotswapping—designed to scale all the way up to running real Chromium directly from `.o` bitcode files without a final link step.

## Why This Matters for AI Coding Agents

Large C++ codebases like Chromium normally bottleneck agentic iteration on slow link, restart, and state-reconstruction cycles. `llvmvm` turns that into a tight, machine-friendly feedback loop:

- **Sub-2s live iteration**: Replaces a 15–60s link + restart + re-navigate cycle with a ~1.8s single-TU (`~2.1–2.5s` 3-TU parallel) `edit .cc -> compile-and-swap -> CDP eval/screenshot` loop—powered by auto-preamble PCH caching, parallel compilation, O0 FastISel swap codegen (~60–140 ms live swaps), and lazy `.meta` hydration—while keeping live browser and DOM state intact.
- **Safe guardrails for speculative edits**: Structured JSON ABI, struct-layout, global, and vtable rejection diffs plus O(1) `llvmvm-ctl rollback` catch incompatible edits before they corrupt or crash the running process.
- **Built-in agent observability**: Per-process Unix JSON-RPC runtime introspection (`llvmvm-ctl inspect`) and live Tier 0 IR tracing (`llvmvm-ctl tier`) plug directly into automated headless `--no-sandbox` + CDP agent harnesses.

## Highlights

- **Direct bitcode execution without linking**: Indexes and executes `.ll`, `.bc`, ThinLTO `.o` (including multi-module `-fsplit-lto-unit`), embedded `.llvmbc`/`.llvm.lto`, regular and GNU thin `.a` archives (`llvm-ar -T -S` without symbol tables), Rust `.rlib` crates (LLVM bitcode `.rcgu.o` members, skipping `lib.rmeta`), and pure-assembly native ELF `.o` objects.
- **Fast startup at Chromium scale (`llvmvm-index`)**: Scans symbol tables in parallel via `irsymtab` / ELF symtabs (without parsing IR function bodies), performs linker-style reachability/COMDAT/weak resolution, discovers static constructors and custom sections, and writes an `mmap`-able flat binary `*.llvmvm.manifest` with an O(1) open-addressed hash table.
- **Tiered execution**:
  - **Tier 0 (`IRInterpreter`)**: Full native LLVM 23 opaque-pointer IR interpreter with bidirectional `libffi` interop (structs-by-value, `byval`, `sret`, varargs, native C callbacks via `ffi_closure`), instruction tracing (`--trace-ir`), and active-frame epoch refcounting.
  - **Tier 1 (Lazy ORC JIT + JITLink)**: Runs inside a contiguous 2 GiB virtual address arena (`CodeModel::Small` PIC), arms function and alias symbols with true lazy-on-first-call 16-byte stubs, compiles only executed modules on demand, and shares a lock-free content-addressed `.o` + `.meta` disk object cache across processes.
  - **Auto tiering (`--tier=auto`)**: Starts in Tier 0 and promotes hot functions atomically to Tier 1 through the same dispatch slot used by live hotswap.
- **Metadata-backed live hotswapping**:
  - Dual-mapped `memfd` RX/RW `TrampolineTable` gives every external and address-taken `static` function an immutable 16-byte `endbr64; jmp [rip+disp32]` stub paired with an 8-byte atomic RW dispatch slot—preserving function pointer, callback, and vtable addresses with zero code patching.
  - `MetadataStore` retains provenance (`DIFile`/`DISubprogram`), DWARF and LLVM `StructType` layout schemas, function signatures, mutable globals / `_ZGVZ*` static-local guards, `_ZTV*`/`_ZTI*`/`_ZTS*` vtables/RTTI, and `DILocation` inlining graphs.
  - `HotswapManager` validates ABI/layout/vtable compatibility before commit (rejecting breaking changes with structured JSON diffs), preserves live mutable state in place, versions read-only constants, supports atomic multi-module swaps and O(1) rollback, and provides both pinned and `SIGRTMIN+5` quiescent reclamation modes.
  - `llvmvm-ctl` talks over per-process Unix JSON-RPC 2.0 sockets (`ps`, `inspect`, `swap`, `compile-and-swap`, `rollback`, `tier`, `watch`) with role targeting (`browser`, `renderer`, `gpu`, `utility`, `zygote`, `all`).
- **Chromium compatibility**:
  - `SHT_CREL` -> `SHT_RELA` in-memory normalization for native assembly `.o` files (e.g. BoringSSL asm) prior to LLVM JITLink.
  - `LowerLTOIntrinsicsPass` for `-fwhole-program-vtables` (`llvm.type.test`, `llvm.type.checked.load*`).
  - Dual-mapped 2 MiB `protected_memory` slab enforcing page alignment, physical containment, and `PROT_READ` protection across lazy loads.
  - `EmulatedTLS` (`__emutls_get_address` with per-thread destructor cleanup) plus native ELF TLS support and `.eh_frame` C++ exceptions.
  - Strict guest-first symbol resolution via scoped `dlopen(..., RTLD_LOCAL)`, `vm_dlsym` (`RTLD_NEXT` / `RTLD_DEFAULT`), `libc_nonshared` shims (`pthread_atfork`, `__stack_chk_fail_local`, `at_quick_exit`), priority-ordered `.init_array*`/`llvm.global_ctors`, and LIFO `__cxa_atexit` teardown.
  - Self-discovering launcher mode (`<exe>.llvmvm.manifest`) plus single-threaded Zygote startup and `pthread_atfork`-safe post-fork child control-server activation.

## Live Chromium Hotswap Screenshots

Real multi-process Chromium 147 running directly from `.o` bitcode files via `chrome-vm` (12 live processes in full-Zygote mode, 0 crashes), before and after a live C++23 hotswap of Blink's `navigator_id.cc` (`obj/third_party/blink/renderer/core/core/navigator_id.o#0`, ~6.2 s, 0 diagnostics, unchanged browser and renderer PIDs), and after O(1) atomic rollback (12.9 ms):

| Before Hotswap | After Live C++ Hotswap | After Rollback |
| :---: | :---: | :---: |
| ![Chromium before live hotswap](docs/screenshots/chrome-before-hotswap.png) | ![Chromium after live C++ hotswap](docs/screenshots/chrome-after-hotswap.png) | ![Chromium after rollback](docs/screenshots/chrome-after-rollback.png) |

## Downsides & Tradeoffs

Running a full C++23/Rust browser directly from unlinked `.o` bitcode with live hotswapping comes with real engineering costs:

- **Cold JIT compile latency & large disk cache**: The first cold run compiles thousands of Chromium translation units on demand (taking minutes across browser, GPU, utility, and renderer processes) and populates a multi-GB persistent `ObjectCache` under `~/.cache/llvmvm/objcache` before subsequent warm runs drop to seconds.
- **Higher RAM/RSS and virtual address overhead**: Retaining `MetadataStore` provenance/schemas/dependency graphs, reserving the 2 GiB contiguous `VMArena`, dual-mapped `memfd` trampoline and lazy-stub pools, page-granular per-TU JITLink allocations (plus the 2 MiB `protected_memory` slab), and pinned retired generations all increase memory footprint relative to a statically linked `chrome` binary.
- **Loss of cross-TU optimizations & indirect call overhead**: Executing pre-link ThinLTO `.o` modules gives up cross-TU ThinLTO inlining and whole-program devirtualization (`LowerLTOIntrinsicsPass` lowers `llvm.type.test`/`llvm.type.checked.load*` back to dynamic checks). Routing calls through `endbr64; jmp [rip+disp32]` trampolines also adds an extra indirect branch and inhibits direct-call optimization (and Tier 0 interpretation is orders of magnitude slower than native code).
- **Tight LLVM bitcode version coupling**: LLVM bitcode is not forward- or backward-compatible across major versions or trunk summary/debug-info changes. `llvmvm` must be built against the exact LLVM revision matching the Clang and `rustc` toolchains producing the bitcode (for example, LLVM 19 cannot parse LLVM 23 ThinLTO summaries or attributes).
- **C++ hotswap limitations**:
  - No automatic live heap migration for ABI-breaking struct/class layouts, mutable global layout changes, or `_ZTV*` vtable slot additions/reordering; incompatible swaps are safely rejected unless `--allow-state-reset` or an explicit `__llvmvm_migrate_<sym>` hook is supplied.
  - Changes to header-inlined functions only take effect for callers whose owning TUs are also swapped (tracked via `DILocation::getInlinedAt()` provenance).
  - Without on-stack replacement (OSR), long-lived frames already on the stack (such as event loops) continue executing the old generation until they return; `Pinned` reclamation keeps those old generations mapped up to a soft budget.
- **Development-only / sandbox incompatibility**: Chromium must be launched with `--no-sandbox` because seccomp-BPF sandboxes block `mprotect(PROT_EXEC)`, `memfd` setup, and Unix control sockets used for live hotswapping. This is a developer/research runtime, not a hardened production browser configuration.
- **Significant ELF/libc/toolchain emulation surface**: Avoiding a final link requires maintaining custom handling for `SHT_CREL` -> `SHT_RELA` normalization, dual-mapped `protected_memory`, `EmulatedTLS` + native ELF TLS, `libc_nonshared.a` symbols (`pthread_atfork`, `__stack_chk_fail_local`, `at_quick_exit`), `vm_dlsym` (`RTLD_NEXT` / `RTLD_DEFAULT`), copy-relocated libc globals (`environ`, stdio), custom `__start_`/`__stop_` sections, `use_allocator_shim = false` / `use_partition_alloc_as_malloc = false`, single-threaded Zygote deferral, and `pthread_atfork` coordination across processes.

## Repository Layout

```text
include/llvmvm/
  core/       Types, config, logging, hashing, and 2 GiB VMArena
  index/      Flat binary manifest format, parallel ManifestIndexer, mmap ManifestReader
  ir/         Multi-module BitcodeLoader (incl. SHT_CREL -> SHT_RELA) and IR lowering/rewrite passes
  jit/        ORC JIT + JITLink engine, ObjectCache (.o + .meta), RuntimeShims, InitRunner
  interp/     Tier 0 LLVM IR interpreter, InterpValue, and bidirectional libffi FFIBridge
  hotswap/    TrampolineTable, MetadataStore, HotswapManager, EpochReclaimer, ControlServer
  vm/         Top-level LLVMVM facade implementing ISwapBackend
src/          Library implementations and CLI tools (llvmvm, llvmvm-index, llvmvm-ctl)
scripts/      Helper scripts for building Chromium bitcode and running a live hotswap demo
tests/        Unit, M1-M3 integration, and Chromium end-to-end verification suites
DESIGN.md     Detailed architecture and compatibility design
```

## Building

### Prerequisites

- Linux x86_64
- CMake >= 3.24 and Ninja
- C++20 compiler (e.g. `g++`)
- `pkg-config` and `libffi` development headers
- **LLVM 23** development install matching the Clang/Rust toolchain that produces your bitcode (configured with `-DLLVM_TARGETS_TO_BUILD=X86 -DLLVM_BUILD_LLVM_DYLIB=ON -DLLVM_LINK_LLVM_DYLIB=ON -DLLVM_ENABLE_RTTI=ON -DLLVM_ENABLE_EH=ON`)

`CMakeLists.txt` checks `LLVM_DIR`, then `$LLVMVM_LLVM_DIR`, then `$HOME/.cache/llvmvm/llvm-23-install/lib/cmake/llvm`, and finally standard CMake `find_package(LLVM)`.

### Configure and Build

```bash
export LLVMVM_LLVM_DIR=/path/to/llvm-23-install/lib/cmake/llvm
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build
```

Built tools:

- `build/src/tools/llvmvm` — VM runtime and auto-discovering launcher
- `build/src/tools/llvmvm-index` — parallel manifest builder and inspector
- `build/src/tools/llvmvm-ctl` — live hotswap and inspection CLI

## Usage

### Run standalone bitcode / IR directly

```bash
./build/src/tools/llvmvm run --tier=1 program.bc -- arg1 arg2
./build/src/tools/llvmvm run --tier=0 --trace-ir='^my_fn' program.ll
./build/src/tools/llvmvm run --tier=auto --tier0-threshold=100 program.o helper.o
```

### Index a large project or Ninja target

```bash
# Index directly from a Ninja build directory (follows subninja & phony aliases)
./build/src/tools/llvmvm-index \
  --ninja-dir "$CHROMIUM_OUT_DIR" \
  --target chrome \
  -o "$CHROMIUM_OUT_DIR/chrome-vm.llvmvm.manifest"

# Inspect manifest stats or symbol ownership
./build/src/tools/llvmvm-index --inspect "$CHROMIUM_OUT_DIR/chrome-vm.llvmvm.manifest" --lookup main
```

### Auto-discovering launcher mode

If `llvmvm` is copied or installed next to a matching `<binary_name>.llvmvm.manifest` (for example, `$CHROMIUM_OUT_DIR/chrome-vm` alongside `$CHROMIUM_OUT_DIR/chrome-vm.llvmvm.manifest`), invoking it forwards all arguments directly to the guest, preserves `/proc/self/exe` resource discovery, and automatically routes spawned subprocesses through `llvmvm` in the same `LLVMVM_SESSION`.

### Live hotswapping

```bash
# List running llvmvm processes (PID, role, epoch, swaps, loaded modules)
./build/src/tools/llvmvm-ctl ps

# Inspect loaded modules, symbol metadata, type layouts, or dependencies
./build/src/tools/llvmvm-ctl inspect <pid> --modules
./build/src/tools/llvmvm-ctl inspect <pid> --symbol <mangled_name>

# Swap a precompiled bitcode/object file into matching live processes
./build/src/tools/llvmvm-ctl swap --role all updated.o

# Recompile one or more TUs in parallel using Ninja flags (fast no-plugin -g0 + auto-preamble PCH)
# and broadcast a single atomic multi-module swap
./build/src/tools/llvmvm-ctl compile-and-swap --role renderer --out-dir "$CHROMIUM_OUT_DIR" path/to/file1.cc path/to/file2.cc

# Or delegate compilation of modified objects to Ninja / a custom build command (never links chrome)
./build/src/tools/llvmvm-ctl compile-and-swap --ninja --role renderer --out-dir "$CHROMIUM_OUT_DIR" path/to/file.cc
./build/src/tools/llvmvm-ctl compile-and-swap --build-cmd "ninja -C {out_dir} {targets}" --pid <pid> --out-dir "$CHROMIUM_OUT_DIR" path/to/file.cc

# Useful compile-and-swap overrides: --opt=0..3, --keep-debug, --keep-plugins, --keep-split-lto, --no-pch, --pch-dir <dir>, -j <N>, --timeout <ms>

# Roll back atomically or toggle execution tier live
./build/src/tools/llvmvm-ctl rollback --role all <module_id>
./build/src/tools/llvmvm-ctl tier --pid <pid> '^my_fn$' 0

# Watch files/directories and auto-swap on save
./build/src/tools/llvmvm-ctl watch --role all path/to/file.cc
```

## Running Chromium from Bitcode

Configure Chromium with ThinLTO bitcode emission and a unified glibc allocator:

```bash
CHROMIUM_SRC=/path/to/chromium/src \
CHROMIUM_OUT_DIR=/path/to/chromium/src/out/LlvmVm \
./scripts/build_chromium_bitcode.sh base_unittests chrome
```

Key GN arguments used by `scripts/build_chromium_bitcode.sh`:

```gn
is_debug = false
is_component_build = false
use_thin_lto = true
thin_lto_enable_optimizations = false
is_cfi = false
use_allocator_shim = false
use_partition_alloc_as_malloc = false
enable_backup_ref_ptr_support = false
symbol_level = 1
ozone_platform_wayland = false
```

Index `chrome`, install `build/src/tools/llvmvm` as `$CHROMIUM_OUT_DIR/chrome-vm`, and launch:

```bash
./build/src/tools/llvmvm-index --ninja-dir "$CHROMIUM_OUT_DIR" --target chrome -o "$CHROMIUM_OUT_DIR/chrome-vm.llvmvm.manifest"
cp build/src/tools/llvmvm "$CHROMIUM_OUT_DIR/chrome-vm"
"$CHROMIUM_OUT_DIR/chrome-vm" --no-sandbox --headless=new --remote-debugging-port=0 http://127.0.0.1:8080/
```

See `scripts/demo_chrome_hotswap.sh` for a live Chromium C++ hotswap and rollback walkthrough.

## Testing

Verified across 21/21 unit and integration tests (including on-disk `ObjectCache` invalidation for `.o` and thin-archive members, `-O0` into `-O2` hotswaps, and parallel multi-file `compile-and-swap` with auto-preamble PCH, `--build-cmd`, and `--ninja`), 19/19 Chromium `base_unittests` tests across 7 subsystems (callbacks, BoringSSL `SHT_CREL` asm, Rust `serde_json_lenient`/`cxx`, `ProtectedMemory`, ICU/`libc++`, and `ThreadLocal` incl. `fork()` death test), and full-Zygote multi-process Chromium 147 rendering with live Blink C++23 hotswap and O(1) rollback:

### Measured Chromium Hotswap & Boot Numbers

On live windowed Chromium 147 (`--enable-features=VerticalTabs`, ~15,500 loaded bitcode modules across 11 processes):

- **Warm `chrome-vm` boot**: **18.0 s** (down from ~58–81 s via lazy `.meta` hydration, zero-copy ELF normalization, dense string/slot lookups, and `MADV_WIPEONFORK` fork detection; `mreg = 0.0 ms`, `hyd = 0`).
- **Live swap only (O0 FastISel, per-TU)**: **60–110 ms** (down from 14–31 s); **atomic 3-TU batch**: **112.5 ms** (down from 68.7 s).
- **End-to-end `compile-and-swap` (warm auto-preamble PCH)**: **1.84 s** for 1 Views TU (`layout_impl.cc`), **2.10–2.50 s** for 3 Views TUs in parallel (cold PCH: ~19–21 s; `--ninja` cache hit: ~9.3 s).
- **O(1) rollback**: **14–20 ms**.
- **On-disk `.o` changes**: `ObjectCache` automatically checks `st_mtim` against the manifest mtime (re-hashing and recompiling stale `.o`/thin-archive members without re-running `llvmvm-index`).

```bash
# Fast unit + integration suites (M1-M3, incl. lazy stubs, MT hotswap, ABI rejection, EH, TLS, fork)
ctest --test-dir build -LE chrome -j 8 --output-on-failure

# Chromium end-to-end suites (requires CHROMIUM_SRC / CHROMIUM_OUT_DIR bitcode build)
ctest --test-dir build -L chrome --output-on-failure
```

Test scripts locate toolchain binaries via `LLVMVM_CLANG`, `LLVMVM_RUSTC`, `LLVMVM_LLVM_BIN`, `CHROMIUM_SRC`, and `CHROMIUM_OUT_DIR` environment variables.
