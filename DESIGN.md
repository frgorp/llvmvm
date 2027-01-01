# `llvmvm`: Architecture & Implementation Design

**Target Platform**: Linux x86_64  
**Primary Goal**: Execute real Chromium directly from LLVM 23 `.o` bitcode files without a final link step (rendering real web pages with Blink + V8 + Skia + Mojo + multi-process execution) and support **live C/C++ hotswapping** on running processes without restart.

---

## 1. Toolchain & Environment Model

| Component | Design Choice |
|---|---|
| **LLVM SDK** | Link `llvmvm` against an LLVM 23 build matching the Clang and Rust toolchains that emit guest bitcode (`libLLVM`, `LLVMConfig.cmake`, X86 target, RTTI+EH, zlib+zstd). Older LLVM releases cannot parse LLVM 23 ThinLTO summaries, new attributes, or debug-info records. |
| **Build System** | CMake >= 3.24 + Ninja + C++20 compiler + `libffi` (via `pkg-config`). `CMakeLists.txt` discovers LLVM via `LLVM_DIR`, `LLVMVM_LLVM_DIR`, `$HOME/.cache/llvmvm/llvm-23-install/lib/cmake/llvm`, or standard `find_package(LLVM)`. |
| **Graphics / Display** | Supports `--headless=new` and X11 (`Xvfb` or live display) using software or hardware GL/Vulkan stacks (e.g. Mesa `llvmpipe`/`lavapipe` or Chromium's bundled ANGLE/SwiftShader). |

---

## 2. Execution Architecture (VM + Scaling to Chrome)

### 2.1 High-Level System Architecture

```text
                         ┌──────────────────────────────────────────┐
                         │  Offline/Incremental Parallel Indexer    │
                         │  `llvmvm-index` (parallel IRSymtab scan) │
                         │  .ll / .bc / .o (split-LTO & ELF) /      │
                         │  .a (normal & thin) / .rlib / ninja      │
                         └────────────────────┬─────────────────────┘
                                              │ emits mmap-able binary
                                              ▼
                                 chrome-vm.llvmvm.manifest
                                              │
┌─────────────────────┐      Unix JSON-RPC    ▼
│  `llvmvm-ctl` CLI   │◄────────────────►┌────────────────────────────────────────────────┐
│  ps / inspect /     │   proc-<pid>.sock│              `llvmvm` Process                  │
│  swap / rollback /  │                  │                                                │
│  compile-and-swap / │                  │  ┌──────────────────────────────────────────┐  │
│  watch / tier       │                  │  │  ControlServer + ProcessRegistry         │  │
└─────────────────────┘                  │  │  + HotswapManager + EpochReclaimer       │  │
                                         │  └───────────┬──────────────────┬───────────┘  │
                                         │              │                  │              │
                                         │              ▼                  ▼              │
                                         │  ┌──────────────────┐ ┌─────────────────────┐  │
                                         │  │  MetadataStore   │ │  TrampolineTable    │  │
                                         │  │  - Provenance    │ │  - RX 16B stubs     │  │
                                         │  │  - TypeSchemas   │ │  - RW atomic slots  │  │
                                         │  │  - Globals/Vtbls │ │  - 16B lazy stubs   │  │
                                         │  │  - Dep/Inline    │ │  (memfd dual-map)   │  │
                                         │  └──────────────────┘ └──────────┬──────────┘  │
                                         │                                  │ atomic jump │
                                         │          ┌───────────────────────┴─────────┐   │
                                         │          ▼                                 ▼   │
                                         │  ┌───────────────────┐       ┌──────────────────────┐
                                         │  │ Tier 0: IR        │◄─────►│ Tier 1: Lazy ORC JIT │
                                         │  │ Interpreter       │libffi │ + JITLink x86_64 ELF │
                                         │  │ (Full LLVM 23 IR, │bridge │ + Native .S/.o pass  │
                                         │  │  trace, tier-up)  │       │ + Disk ObjectCache   │
                                         │  └───────────────────┘       └──────────┬──────────┘
                                         │                                         │
                                         │  ┌──────────────────────────────────────▼───┐
                                         │  │ RuntimeShims & Guest External Lib Pool   │
                                         │  │ - emutls (__emutls_get_address)          │
                                         │  │ - vm_dlsym (RTLD_NEXT / RTLD_DEFAULT)    │
                                         │  │ - libc_nonshared (pthread_atfork, ...)   │
                                         │  │ - __cxa_atexit, weak=0, __start_/__stop_ │
                                         │  │ - virtual /proc/self/exe, pthread_atfork │
                                         │  │ - Scoped dlopen(RTLD_LOCAL) syslibs      │
                                         │  └──────────────────────────────────────────┘
                                         └────────────────────────────────────────────────┘
```

### 2.2 Supported Input Formats (`BitcodeLoader` & `llvmvm-index`)

1. **Textual IR (`.ll`)** and **Standalone Bitcode (`.bc`)**: Direct execution via `llvmvm run foo.ll` (generates a temporary manifest automatically).
2. **ThinLTO Bitcode `.o` Files (including `-fsplit-lto-unit`)**:
   - Chromium's `use_thin_lto = true` passes `-flto=thin -fsplit-lto-unit -fwhole-program-vtables`, writing **two concatenated bitcode modules** into a single `.o` file (Module 0: ThinLTO code; Module 1: Regular LTO vtables/type metadata).
   - Always enumerated via `llvm::getBitcodeModuleList(MemBufRef)` and indexed per `(file_path, sub_module_index)` pair.
3. **Embedded & Fat-LTO ELF Objects**:
   - Extracts bitcode from `.llvmbc` or `.llvm.lto` ELF sections when present.
4. **Static Archives (`.a`), GNU Thin Archives (`!<thin>`), and Rust `.rlib` Archives**:
   - Handles GNU thin archives built with `llvm-ar -T -S` (which omit `/` symbol tables) by iterating member paths relative to the archive directory directly.
   - Inside Rust `.rlib` archives, indexes `.rcgu.o` bitcode and native ELF members while skipping `lib.rmeta` / `*.rmeta` by filename (note that `lib.rmeta` begins with `\x7fELF`).
   - Also indexes static archives passed directly inside `${libs}` (such as `libclang_rt.builtins.a`).
5. **Pure-Assembly Native ELF `.o` Passthrough (incl. `SHT_CREL`)**:
   - Pure-assembly `.S`/`.asm` objects (e.g. BoringSSL, FFmpeg, libvpx, libyuv, V8 embedded builtins) are detected via ELF magic without bitcode payload, indexed via `SHT_SYMTAB`, and loaded natively through JITLink.
   - `BitcodeLoader::normalizeNativeElfObject()` decodes Chromium's `SHT_CREL` relocation sections (`-Wa,--crel,--allow-experimental-crel`) into standard `SHT_RELA` sections in memory and unifies duplicate `SHF_ALLOC` section permissions (e.g. `protected_memory` `R--` vs `RW-`) by bitwise OR, matching `ld.lld`.
6. **External Shared Libraries (`.so`)**:
   - Recorded from `-l<name>`, `-L<dir>`, `-Wl,-rpath`, and explicit `.so` link inputs and loaded via scoped `dlopen(..., RTLD_NOW | RTLD_LOCAL)`.

### 2.3 Scaling to Chrome: Offline Parallel Manifest Index (`llvmvm-index`)

1. **Zero-IR-Parsing Indexing via `irsymtab`**:
   - Reads either direct CLI inputs, response files, or a Chromium Ninja target (`--ninja-dir <out_dir> --target <name>`). Follows `subninja` directives and `phony` aliases directly without depending on transient `*.rsp` files that Ninja may remove after linking.
   - Scans only bitcode symbol tables (`irsymtab::Reader` / `IRObjectFile::readIRSymtab`) and ELF symbol tables in parallel across all available CPU cores—never parsing function bodies.
2. **Exact Linker Reachability & Symbol Resolution**:
   - Performs `ld.lld`-style archive/library reachability BFS from entry and exported roots.
   - Resolves Strong, Weak, LinkOnceODR, WeakODR, Common, and atomic COMDAT groups deterministically.
   - Distinguishes real functions from module-level inline-asm symbols (empty `IRName`) and preserves executable bitcode `GlobalAlias`es (C++ `C1`/`D1` ctor/dtor aliases) with `kSymFlagFunction` so vtable references can be lazy-stubbed too.
   - Extracts priority-sorted constructor modules (`llvm.global_ctors` and `.init_array*`), custom `__start_<sec>`/`__stop_<sec>` section contributors, and native ELF `STT_TLS` symbol sets.
3. **Memory-Mappable Flat Binary Format (`*.llvmvm.manifest`)**:
   - Open-addressed 64-bit hash table (`xxHash64(symbol_name) -> {module_id, flags, linkage, kind}`) for O(1) lock-free lookup without heap allocation.
   - Module, constructor, external library, rpath, custom-section, and native-TLS tables.

### 2.4 Tiered Execution Engine

#### Tier 0: Native LLVM 23 IR Interpreter (`IRInterpreter`)
- Executes LLVM 23 opaque-pointer (`ptr`) IR directly: arbitrary-width ints, FP types, native host memory `alloca`, `load`/`store` (normal/volatile/atomic), `DataLayout`-exact `getelementptr`, casts, `phi`, `select`, `br`/`switch`/`indirectbr`, aggregates, vectors, `cmpxchg`/`atomicrmw`/`fence`, `call`/`invoke`/`landingpad`/`resume`, x86_64 SysV `va_list`, and common intrinsics.
- Supports `InlineAsm` Tier 1 fallback, `--trace-ir=<regex>` instruction tracing, `EpochReclaimer::Tier0FrameGuard` active-frame refcounting, and hotness-driven tier-up callbacks.
- Uses a cached bidirectional **`libffi` bridge (`FFIBridge`)** supporting structs-by-value, `byval`, `sret`, varargs, and native/JIT -> Tier 0 `ffi_closure` callbacks.

#### Tier 1: Lazy ORC JIT + JITLink + Persistent Object Cache (`JITEngine`)
- **2 GiB Contiguous Virtual Address Arena (`VMArena`)**: Reserves one `PROT_NONE` 2 GiB VA region partitioned into Trampoline RX, Dispatch RW, and JIT Code/ROData slab (plus a dual-mapped 2 MiB `protected_memory` slab). Keeps all x86_64 32-bit PC-relative relocations within ±2 GiB under `CodeModel::Small` PIC.
- **True Lazy-On-First-Call Function Stubs**:
  - In Tier 1, `ManifestDefGenerator::tryToGenerate()` publishes `StubAddr(slot)` backed by a 16-byte lazy stub (`endbr64; push imm32(slot); jmp [rip+disp32]`) for bitcode `SymbolKind::Function` and executable C++ `C1`/`D1` `GlobalAlias` symbols—without compiling the owning module when referenced by vtables or callers.
  - On first call, `__llvmvm_lazy_resolve_asm` preserves all x86_64 SysV integer/SSE registers, invokes `llvmvm_lazy_resolve(slot_id)`, compiles/loads the module (hitting the disk cache when warm), waits until the requested `$llvmvm_v1` body reaches `SymbolState::Ready` (never batch-upgrading sibling slots in the same split-LTO `LinkGraph` whose vtables may still be in fixups), atomically upgrades **only** that slot via `casTarget(slot, lazy_stub, body_addr)`, and tail-jumps with zero stack frame.
  - Eagerly added gen-1 modules also arm newly allocated `TrampolineTable` slots with lazy stubs before exposing `StubAddr`, ensuring no slot is ever `nullptr`.
- **Fast Backend Pipeline, Lazy `.meta` Hydration & Parallel Batching**:
  - Runs only lightweight IR prep (`LowerLTOIntrinsicsPass`, `TLSModelPass`, `HotswapRewritePass`) followed by X86 CodeGen (skipping redundant `-O2` opt passes on pre-optimized ThinLTO bitcode). Synchronous fast path serves warm cache hits with zero thread spawns; cold batches compile across temporary worker threads joined before return (keeping Zygote single-threaded).
  - **Lazy `.meta` Hydration (`setLazyMetadataHydration`)**: At boot, `ObjectCache::lookupFast()` uses a zero-alloc `LVMETA01` skip-reader to pull only trampoline bindings and ctors while deferring full `MetadataStore` deserialization/registration and live binding replay until a swap or inspect targets that module (`setHydrator` / `setDeferredCounts`; hot-path `getSymbol()` and `ps` never hydrate).
  - **Fast Swap Compilation (`compileModulesForSwapBatch`)**: Defaults swap backend CodeGen to `CodeGenOptLevel::None` (FastISel, overridable via `LLVMVM_SWAP_OPT`), disambiguates duplicate gen-2 `linkonce_odr` body symbols with `$g<seq>`, and parallelizes parse/metadata/passes/codegen/normalization across multi-module swaps.
  - **Zero-Copy ELF Normalization**: `BitcodeLoader::normalizeElfBuffer()` skips copying clean ELF buffers and uses a `DenseMap<StringRef, uint64_t>` over `shstrtab`.
- **Content-Addressed Persistent Disk Object Cache (`ObjectCache`)**: Stores `<cache>/<key[0..1]>/<key>.o` and companion `.meta` (`ModuleMetadataExtract` sidecar) keyed by `SHA256(bitcode_sha256 | sub_module_index | target_cpu | codegen_opt | kObjectCacheAbiSalt)`. Atomic temp-write + `rename()` allows lock-free sharing across all Chrome processes. An O(1) `st_mtim` check against `manifest_mtime_ns_` automatically re-hashes and recompiles modified on-disk `.o`, `.a`, or thin-archive members without re-running `llvmvm-index`.

#### Tiering Modes
- `--tier=0`: Execute all IR in Tier 0 `IRInterpreter` (native `.S`/`.so` via `libffi`).
- `--tier=1` *(default)*: Lazy Tier 1 ORC/JITLink with true lazy stubs and disk object cache; optional `--interpret=<regex>` forces selected symbols into Tier 0.
- `--tier=auto --tier0-threshold=N`: Starts in Tier 0 and atomically promotes hot functions to Tier 1 through their `TrampolineTable` dispatch slot.

---

## 3. Metadata Retention & Live Hotswap Architecture

### 3.1 Canonical Stable Indirection (`TrampolineTable`)
- Every external function, executable C++ alias, and address-taken local (`static`) function (`<module_id>::<local_name>`) receives an immutable 16-byte RX stub (`endbr64; jmp qword ptr [rip + disp32]; int3 x 6`) paired with an 8-byte aligned RW `std::atomic<void*>` dispatch slot.
- Stubs and lazy stubs live in separate dual-mapped `memfd_create` (`RX` + `RW` alias) pools so allocating new stubs never calls `mprotect` on live executable pages, using a 4 KiB `MADV_WIPEONFORK` sentinel page (with `getpid()` fallback) to lazily clone private mappings across `fork()`/`clone()` with zero hot-path syscalls.
- Compiled bodies use versioned symbols (`<canonical>$llvmvm_v<N>`), while all calls, vtables, callbacks, and `dlsym` lookups permanently bind to `StubAddr(slot)`.

### 3.2 Retained Metadata Schema (`MetadataStore`)
- `ModuleProvenance`: canonical module ID, source file, `DIFile` headers, producer, SHA-256, generation, defined/referenced symbols, and `DILocation::getInlinedAt()` inlining provenance.
- `SymbolMetadata`: mangled/demangled name, kind/linkage, generation, trampoline slot, canonical/impl addresses, tier, size/align, constant/TLS/`_ZGVZ*` guard flags, `FunctionSignature`, `_ZTV*` vtable slots, and source file/line.
- `TypeSchema`: field names, bit offsets, sizes, and SHA-256 layout hashes extracted from DWARF `DICompositeType` (when present) with LLVM `StructType` fallback.
- Compact binary `.meta` sidecar serialization (`LVMETA01`) for `ObjectCache` and JSON endpoints for `llvmvm-ctl inspect`.

### 3.3 State Preservation, Validation & Atomic Transactions
- **Split-LTO Expansion**: Swapping a multi-module `-fsplit-lto-unit` `.o` without `--sub-module` automatically expands all sub-modules (`#0`, `#1`, ...) into the same atomic transaction so `_ZTV*` vtable checks in `#1` are always validated alongside `#0`.
- **Mutable Globals & Static-Locals (`_ZZ*` / `_ZGVZ*`)**: Compatible definitions are converted to external declarations bound to existing live addresses; newly added globals allocate fresh storage and run their new constructors once before dispatch slots flip.
- **Read-Only Constants**: Versioned per generation so updated strings/constants take effect immediately without racing in-flight frames.
- **Vtables & RTTI**: Preserved at canonical addresses; compatible derived overrides patch individual slots atomically, while ABI-breaking struct/signature/global/vtable changes are rejected cleanly with structured JSON diffs (unless `--allow-state-reset` or `__llvmvm_migrate_<sym>` is provided).
- **Atomic Multi-Module Swap & O(1) Rollback**: Validates all inputs, compiles all candidates, runs migration hooks/new ctors, snapshots outgoing slots, and flips all dispatch slots under `swap_mu_` while advancing `epoch`.

### 3.4 Thread-Safe Reclamation (`EpochReclaimer`)
- Tier 0 frames maintain exact atomic RAII refcounts (`Tier0FrameGuard`).
- Default `Pinned` mode retains retired generations up to a soft memory budget (zero UAF on long-running loops + O(1) rollback).
- Optional `StackScan` mode samples threads with `SIGRTMIN+5` (avoiding Chrome/V8 signals) before reclaiming `ResourceTracker`s.

### 3.5 Live Hotswap Control Plane (`ControlServer` & `llvmvm-ctl`)
- Per-process Unix JSON-RPC 2.0 socket (`$XDG_RUNTIME_DIR/llvmvm/<session>/proc-<pid>.sock`) + atomic `proc-<pid>.json` descriptor with auto-detected role (`browser`, `renderer`, `gpu`, `utility`, `zygote`, `standalone`).
- `llvmvm-ctl` commands: `ps`, `inspect`, `swap`, `compile-and-swap` (accepts multiple `.cc` files compiled in parallel into one atomic multi-module swap, strips AST plugins with `-g0 -fno-split-lto-unit -fno-whole-program-vtables -w`, caches auto-preamble PCHs with `-fpch-instantiate-templates` and depfile/PCM mtime validation under `~/.cache/llvmvm/pch/`, and supports `--ninja` / `--build-cmd` external object-only builds plus `timings_ms` reporting), `rollback`, `tier`, and `inotify`-based `watch`.

---

## 4. Chrome Compatibility Plan

1. **Bitcode & LTO Parity**: Exact LLVM 23 match; `getBitcodeModuleList()` for `-fsplit-lto-unit`; `LowerLTOIntrinsicsPass` for `-fwhole-program-vtables` (`llvm.type.test`, `llvm.type.checked.load*`).
2. **Allocator & Library Isolation**: Build Chromium with `use_allocator_shim = false`, `use_partition_alloc_as_malloc = false`, and `enable_backup_ref_ptr_support = false` so guest code and host `.so`s share one glibc allocator. Strict guest-first lookup with `dlopen(..., RTLD_LOCAL)` prevents host `libLLVM` dependencies (`zlib`, `zstd`, `libxml2`) from leaking into guest code.
3. **Exceptions, TLS, Ctors & Special Symbols**:
   - `.eh_frame` registered via JITLink `EHFrameRegistrationPlugin`.
   - `EmulatedTLS` (`__emutls_get_address` with per-thread `pthread_key_t` tables and LIFO `__cxa_thread_atexit` cleanup) avoids glibc static `PT_TLS` exhaustion and supports newly hotswapped `thread_local` variables. Native ELF TLS is handled via a JITLink plugin.
   - `InitRunner` executes `llvm.global_ctors` and `.init_array*` (including Rust `ARGV_INIT_ARRAY` at priority 99) in strict `(priority, link_order)` passing `(argc, argv, environ)`; `RuntimeShims` handles LIFO `__cxa_atexit`/`atexit`.
   - `RuntimeShims` covers `vm_dlsym` (`RTLD_NEXT` -> external library pool for `localtime`/`getaddrinfo` overrides; `RTLD_DEFAULT`/self -> guest first), `vm_dlopen` (`$ORIGIN` expansion), weak-undef -> `nullptr`, `.symver` -> `dlvsym`, copy-relocated libc globals (`environ`, stdio, getopt), `libc_nonshared.a` symbols (`pthread_atfork`, `at_quick_exit`, `__stack_chk_fail_local`), and ELF boundary symbols.
   - Dual-mapped 2 MiB `protected_memory` slab satisfies page alignment, physical containment, and `PROT_READ` enforcement across concurrent lazy loads.
4. **Multi-Process & Zygote**:
   - Installing `llvmvm` as `<out_dir>/chrome-vm` next to `chrome-vm.llvmvm.manifest` solves `/proc/self/exe` resource lookup and automatically routes spawned subprocesses through `llvmvm` in the same `LLVMVM_SESSION`.
   - `ProcessRole::Zygote` keeps `compile_threads = 1` and defers `ControlServer` thread startup until `afterForkChild()` to satisfy Chromium's single-threaded Zygote check, then re-detects the child's live role from `/proc/self/cmdline`.

---

## 5. Downsides & Tradeoffs

- **Cold JIT latency & multi-GB disk `ObjectCache`**: First cold boot compiles thousands of translation units lazily before the shared `~/.cache/llvmvm/objcache` warms up for fast subsequent startups.
- **Higher RAM/RSS & VA overhead**: `MetadataStore` retention, the 2 GiB `VMArena`, dual-mapped `memfd` trampoline/lazy-stub pools, page-aligned per-TU JITLink slabs, the 2 MiB `protected_memory` slab, and pinned retired generations all add overhead compared to a native linked binary.
- **No cross-TU ThinLTO & trampoline indirection**: Pre-link `.o` execution sacrifices cross-TU ThinLTO inlining and whole-program devirtualization, adds an indirect `jmp [rip+disp32]` hop on hotswappable calls, and relies on Tier 0 interpretation only for small/targeted workloads.
- **Exact LLVM bitcode version coupling**: Must link against the exact LLVM commit/version matching the Clang and `rustc` compilers generating guest bitcode (no cross-version bitcode compatibility).
- **C++ hotswap limits**: Rejects ABI-breaking struct/vtable/global layout edits without automatic live heap migration (requires `--allow-state-reset` or `__llvmvm_migrate_<sym>`); header-inlined edits require swapping affected callers; long-lived stack frames remain on old generations without OSR.
- **Sandbox incompatibility (dev-only)**: Requires Chromium `--no-sandbox` since seccomp-BPF blocks `mprotect(PROT_EXEC)` and Unix control sockets.
- **Toolchain/ELF/libc maintenance surface**: Ongoing compatibility cost for `SHT_CREL` -> `SHT_RELA`, `protected_memory`, `EmulatedTLS`, `libc_nonshared`, `RTLD_NEXT`, copy-relocated libc globals, `use_allocator_shim = false`, single-threaded Zygote, and `pthread_atfork` state cloning.

---

## 6. Phased Milestones

- **M1 (Core VM, IR Interpreter, Lazy JIT & Indexer)**: Multi-TU C++23 + Rust `.rlib` + `SHT_CREL` `.S` + thin `.a` execution identical under `--tier=0`, `--tier=1`, and `--tier=auto`; warm `ObjectCache` with `.meta` sidecars; true lazy function stubs under concurrent first-call stress; parallel indexing of Chromium `base_unittests`.
- **M2 (Metadata Store & Multithreaded Live Hotswap)**: 32-thread live C++ stress test verifying preserved state, invariant function pointer/vtable addresses, fresh RO constants, ABI/struct/signature/global/split-LTO-vtable rejection diffs, atomic multi-module swaps, O(1) rollback, and live Tier 1 <-> Tier 0 switching.
- **M3 (C/C++ ABI, ELF, Exceptions, TLS & Multi-Process)**: Cross-boundary C++ exceptions, `thread_local` destructors + hotswapped `thread_local`, `RTLD_NEXT` `localtime`, weak=0, multi-TU `__start_`/`__stop_` custom sections, guest vs host `zlib` isolation, `fork()` + `pthread_atfork`, and self-discovering launcher + role targeting.
- **M4 (Real Chromium Bitcode Execution & Live Hotswap)**: Chromium `base_unittests`, full multi-process `chrome-vm` rendering real HTML/CSS/JS (with screenshots and `llvmvm-ctl ps`/`inspect` telemetry), Zygote mode, and live C++ hotswap + rollback on running Chrome without restarting PIDs.
