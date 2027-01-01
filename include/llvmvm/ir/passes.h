#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/metadata_store.h"

namespace llvm {
class Module;
}  // namespace llvm

namespace llvmvm::ir {

// Versioned ABI salt hashed into every ObjectCache key so any change to
// HotswapRewritePass / LowerLTOIntrinsicsPass / TLSModelPass cleanly invalidates
// old cached `.o` + `.meta` artifacts.
inline constexpr std::string_view kObjectCacheAbiSalt =
    "llvmvm-abi-v2:trampoline-body-vN:emutls:lower-wpd-v1:init-array-ctors";

struct HotswapPassOptions {
  std::string module_id;            // Canonical module ID (e.g. "obj/foo/bar.o#0")
  GenerationId generation = 1;      // 1 for initial/cached build; >=2 for live hotswaps

  // Mutable globals/vtables/RTTI to preserve in place during hotswap (generation >= 2):
  // Any defined global in this set is converted to an `external` declaration so JITLink
  // binds it directly to its existing live address instead of allocating fresh storage!
  std::unordered_map<std::string, void*> preserved_globals;

  // Globals/functions to suppress from llvm.global_ctors during hotswap (already initialized).
  bool suppress_existing_ctors = false;
  std::unordered_set<std::string> already_initialized_globals;

  // When true (generation == 1 / cached .o builds), guarantees 100% address-independent output:
  // - All hotswappable functions (external + address-taken local `static` functions) have:
  //   * canonical symbol name: mangled name (external) OR `<module_id>::<local_name>` (local)
  //   * compiled body emitted under: `<canonical_name>$llvmvm_v<generation>`
  //   * all call sites and address-taking references inside the module targeting `<canonical_name>`
  //     (resolved via standard ELF relocations to `TrampolineTable::getStubAddr(slot)`!).
  bool rewrite_calls_through_trampolines = true;
};

struct RewriteResult {
  // (canonical_name, versioned_body_name) for every function that needs a trampoline slot.
  std::vector<std::pair<std::string, std::string>> trampoline_bindings;
  // Newly introduced static constructors (priority, canonical_ctor_name) to invoke on load/swap.
  std::vector<std::pair<uint32_t, std::string>> ctors;
  // Read-only constants that were versioned for generation >= 2.
  std::vector<std::string> versioned_constants;
};

// Extracts rich ModuleMetadataExtract (provenance, DIFile headers, DISubprogram source lines,
// DILocation::getInlinedAt() inlining graph, DWARF DICompositeType + LLVM StructType schemas,
// FunctionSignatures, mutable globals, _ZGVZ* guards, _ZTV* vtable slots, ctors) BEFORE passes
// mutate the module.
hotswap::ModuleMetadataExtract extractModuleMetadata(
    const llvm::Module& M,
    const std::string& module_id,
    const std::string& bitcode_sha256);

// Lowers/strips Chromium `-fwhole-program-vtables` & LTO intrinsics:
// - Erases llvm.assume users of llvm.type.test / llvm.public.type.test and replaces them with i1 true
// - Lowers llvm.type.checked.load / llvm.type.checked.load.relative to direct vtable loads + i1 true
// Keeps dynamic virtual dispatch intact (required for live hotswap and avoids X86 ISel crashes).
Error runLowerLTOIntrinsicsPass(llvm::Module& M);

// Normalizes ELF TLS models in bitcode modules so TargetOptions.EmulatedTLS works cleanly
// across arbitrary lazy-loaded & hotswapped modules without exhausting glibc's static PT_TLS.
// Any symbol in `native_elf_tls_symbols` keeps native GeneralDynamic TLS.
Error runTLSModelPass(
    llvm::Module& M,
    const std::unordered_set<std::string>& native_elf_tls_symbols);

// Applies hotswap indirection & state-preservation transformations (enforcing canonical naming
// invariants and address-independence for ObjectCache).
Result<RewriteResult> runHotswapRewritePass(
    llvm::Module& M,
    const HotswapPassOptions& opts);

}  // namespace llvmvm::ir
