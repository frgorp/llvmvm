#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm::hotswap {

struct FunctionSignature {
  uint32_t calling_conv = 0;  // llvm::CallingConv::ID
  bool is_vararg = false;
  std::string return_type_fp;
  std::vector<std::string> param_fps;

  bool operator==(const FunctionSignature& o) const = default;
};

struct StructFieldSchema {
  std::string name;
  uint64_t offset_bits = 0;
  uint64_t size_bits = 0;
  std::string type_fingerprint;

  bool operator==(const StructFieldSchema& o) const = default;
};

struct TypeSchema {
  std::string type_name;
  uint64_t size_bytes = 0;
  uint32_t alignment = 0;
  bool from_dwarf = false;
  std::vector<StructFieldSchema> fields;
  std::string layout_hash;
};

struct SymbolMetadata {
  std::string mangled_name;
  std::string demangled_name;
  std::string module_id;       // Canonical module ID (e.g. "obj/chrome/.../foo.o#0")
  SymbolKind kind = SymbolKind::Unknown;
  LinkageKind linkage = LinkageKind::External;
  GenerationId generation = 1;
  SlotId trampoline_slot = kInvalidSlotId;
  void* canonical_addr = nullptr;     // StubAddr (fn) or persistent data address (global/vtable)
  void* current_impl_addr = nullptr;  // Current JIT body or Tier 0 FFI closure
  Tier current_tier = Tier::Tier1Jit;
  uint64_t size_bytes = 0;
  uint32_t alignment = 0;
  bool is_constant = false;
  bool is_tls = false;
  bool is_static_guard = false;       // Itanium _ZGVZ* static-local guard
  bool is_address_taken_local = false;
  std::string type_fingerprint;
  std::optional<FunctionSignature> fn_sig;
  std::vector<std::string> vtable_slots;  // Ordered canonical symbols for _ZTV*
  std::string source_file;
  uint32_t source_line = 0;
};

struct ModuleProvenance {
  std::string module_id;
  std::string source_file;
  std::vector<std::string> included_headers;
  std::string producer;
  std::string bitcode_sha256;
  std::string compile_command;
  GenerationId generation = 1;
  std::vector<std::string> defined_symbols;
  std::vector<std::string> referenced_symbols;
  // Maps inlined callee (symbol/location) -> local functions that inlined it (from DILocation).
  std::unordered_map<std::string, std::vector<std::string>> inlined_sites;
};

// Lightweight, serializable bundle extracted from an LLVM Module during cold compile
// AND stored as a `.meta` sidecar in ObjectCache so warm cache hits retain full metadata
// without re-parsing bitcode!
struct ModuleMetadataExtract {
  ModuleProvenance provenance;
  std::vector<SymbolMetadata> symbols;
  std::vector<TypeSchema> types;
  // Pairs of (canonical_symbol_name, versioned_body_symbol_name) needing trampoline binding
  std::vector<std::pair<std::string, std::string>> trampoline_bindings;
  // Static constructors discovered in llvm.global_ctors: (priority, canonical_ctor_fn_name)
  std::vector<std::pair<uint32_t, std::string>> ctors;
};

struct CompatibilityDiff {
  enum class Severity { Info, Warning, Breaking };
  Severity severity = Severity::Breaking;
  std::string category;  // "struct_layout", "fn_signature", "global_layout", "vtable", "inlined_callee"
  std::string name;
  std::string detail;
};

class MetadataStore {
 public:
  MetadataStore() = default;
  ~MetadataStore() = default;

  // Registers or updates a module's extracted metadata (thread-safe).
  void registerModule(const ModuleMetadataExtract& extract);

  // Updates runtime addresses/tiers after JIT linking or hotswap commit.
  void updateSymbolBinding(std::string_view mangled_name,
                           SlotId trampoline_slot,
                           void* canonical_addr,
                           void* current_impl_addr,
                           Tier tier,
                           GenerationId generation);

  std::optional<SymbolMetadata> getSymbol(std::string_view mangled_name) const;
  std::optional<ModuleProvenance> getModule(std::string_view module_id) const;
  std::optional<TypeSchema> getType(std::string_view type_name) const;

  std::vector<ModuleProvenance> listModules() const;
  std::vector<SymbolMetadata> listModuleSymbols(std::string_view module_id) const;
  std::vector<SymbolMetadata> listAllSymbols() const;

  // Resolves an input module hint (exact ID, suffix, source file, or overlapping symbols)
  // to an existing registered module_id, if any.
  std::optional<std::string> resolveModuleId(
      std::string_view hint_module_id,
      std::string_view source_file,
      const std::vector<SymbolMetadata>& candidate_symbols) const;

  // Updates a module's stored generation number (e.g. during O(1) rollback).
  void setModuleGeneration(std::string_view module_id, GenerationId generation);

  // Computes canonical SHA-256 layout hash for a TypeSchema.
  static std::string computeTypeLayoutHash(const TypeSchema& schema);

  // Returns modules referencing or inlining `symbol_name`.
  std::vector<std::string> findDependentModules(std::string_view symbol_name) const;
  std::vector<std::string> findModulesInlining(std::string_view symbol_or_loc) const;

  // Validates candidate metadata for hotswap against currently live state:
  // checks TypeSchema layout, FunctionSignature ABI, mutable global size/align/type,
  // _ZTV vtable slot compatibility, and reports warnings for cross-module inlining.
  std::vector<CompatibilityDiff> validateSwapCandidate(
      const std::string& module_id,
      const ModuleMetadataExtract& candidate) const;

  // Returns map of preserved mutable globals/vtables/RTTI (name -> existing canonical_addr)
  // that HotswapRewritePass should convert into external declarations in `candidate`.
  std::unordered_map<std::string, void*> collectPreservedGlobals(
      const std::string& module_id,
      const ModuleMetadataExtract& candidate,
      bool allow_state_reset = false) const;

  // Compact binary/JSON `.meta` sidecar serialization for ObjectCache.
  static Result<std::string> serializeExtract(const ModuleMetadataExtract& extract);
  static Result<ModuleMetadataExtract> deserializeExtract(std::string_view data);

  // JSON inspection helpers for `llvmvm-ctl inspect`.
  std::string toJsonModules() const;
  std::string toJsonSymbol(std::string_view mangled_name) const;
  std::string toJsonModuleDetail(std::string_view module_id) const;
  std::string toJsonType(std::string_view type_name) const;
  std::string toJsonDependencies(std::string_view symbol_name) const;

  size_t moduleCount() const;
  size_t symbolCount() const;

  void lockForFork() { mu_.lock(); }
  void unlockAfterFork() { mu_.unlock(); }

 private:
  mutable std::mutex mu_;
  std::unordered_map<std::string, ModuleProvenance> modules_;
  std::unordered_map<std::string, SymbolMetadata> symbols_;
  std::unordered_map<std::string, TypeSchema> types_;
  // Tracks which module first registered each TypeSchema and which bare type names
  // collided across distinct gen-1 modules (e.g. Clang `-gsimple-template-names` templates
  // like `blink::Vector`, `std::__Cr::unique_ptr`, `blink::StaticSingleton`).
  std::unordered_map<std::string, std::string> type_owner_module_;
  std::unordered_set<std::string> ambiguous_types_;
  // Reverse dependency graph: symbol_name -> sorted unique module_ids referencing it
  std::unordered_map<std::string, std::vector<std::string>> rev_deps_;
  // Reverse inlining index: inlined callee/location -> module_ids that inlined it
  std::unordered_map<std::string, std::vector<std::string>> inlined_by_;
};

}  // namespace llvmvm::hotswap
