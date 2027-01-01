#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/index/manifest_format.h"

namespace llvmvm::index {

struct ModuleDescriptor {
  ModuleId module_id = kInvalidModuleId;
  std::string canonical_id;
  std::string file_path;
  std::string member_name;
  uint64_t member_offset = 0;
  uint64_t member_size = 0;
  uint32_t sub_module_index = 0;
  ManifestModuleKind kind = ManifestModuleKind::Bitcode;
  uint32_t flags = 0;
  uint32_t link_order = 0;
  std::string content_sha256_hex;
};

struct SymbolLookupResult {
  std::string_view name;
  ModuleId module_id = kInvalidModuleId;
  uint16_t flags = 0;
  LinkageKind linkage = LinkageKind::External;
  SymbolKind kind = SymbolKind::Unknown;
};

// Zero-copy mmap-backed reader for *.llvmvm.manifest (<50ms startup for Chrome).
// Also supports constructing an in-memory manifest for direct `llvmvm run foo.bc` runs.
class ManifestReader {
 public:
  ManifestReader() = default;
  ~ManifestReader();

  ManifestReader(const ManifestReader&) = delete;
  ManifestReader& operator=(const ManifestReader&) = delete;

  // Opens and mmaps an existing binary manifest file.
  Error open(const std::string& manifest_path);

  // Closes mmap cleanly.
  void close();

  bool isOpen() const { return mapped_data_ != nullptr; }

  // O(1) lock-free lookup in the mmap'd open-addressed hash table.
  std::optional<SymbolLookupResult> lookupSymbol(std::string_view name) const;

  std::optional<ModuleDescriptor> getModule(ModuleId id) const;
  std::optional<ModuleId> findModuleByCanonicalId(std::string_view canonical_id) const;
  std::optional<ModuleId> findModuleByFilePath(std::string_view file_path,
                                               uint32_t sub_module_index = 0) const;

  uint32_t moduleCount() const;
  uint32_t symbolCount() const;

  std::string_view baseDir() const;
  std::string_view entrySymbol() const;

  // Priority-sorted list of modules that contain static constructors.
  std::vector<ManifestCtorEntry> getConstructors() const;

  // External shared libraries (-l names or paths) and RPATH search dirs.
  std::vector<std::string> getExternalLibs() const;
  std::vector<std::string> getRPaths() const;

  // Returns all modules defining custom section `section_name` (for __start_/__stop_ synthesis).
  std::vector<ModuleId> getCustomSectionModules(std::string_view section_name) const;
  std::vector<std::string> getCustomSectionNames() const;

  // Set of symbol names defined as native ELF STT_TLS (must bypass EmulatedTLS).
  std::unordered_set<std::string> getNativeTlsSymbols() const;

  // Iterates all occupied buckets in the mmap'd symbol table (zero heap allocations).
  void forEachSymbol(
      const std::function<void(std::string_view name, ModuleId mod_id, SymbolKind kind)>& fn) const;

  // Returns the subset of `candidate_mods` that define at least one symbol whose name
  // matches any needle in `needles` (ASCII case-insensitive substring search).
  std::unordered_set<ModuleId> collectModulesMatchingPatterns(
      const std::unordered_set<ModuleId>& candidate_mods,
      const std::vector<std::string>& needles) const;

 private:
  std::string_view getString(uint32_t offset) const;

  const uint8_t* mapped_data_ = nullptr;
  size_t mapped_size_ = 0;
  int fd_ = -1;
  const ManifestHeader* header_ = nullptr;
};

}  // namespace llvmvm::index
