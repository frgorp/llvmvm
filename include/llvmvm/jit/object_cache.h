#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/metadata_store.h"

namespace llvm {
class MemoryBuffer;
}

namespace llvmvm::jit {

// Opt tag of objects that went through the ThinLTO post-link IR pipeline at O2 before O2
// codegen. Bump the version when that pipeline changes. Plain codegen levels use "0".."3".
inline constexpr std::string_view kPostLinkOptTag = "2-postlink-v1";

struct CachedObjectBundle {
  std::unique_ptr<llvm::MemoryBuffer> object_buffer;  // Compiled relocatable ELF .o
  hotswap::ModuleMetadataExtract metadata;            // Companion `.meta` sidecar
};

struct CachedBindingsBundle {
  std::unique_ptr<llvm::MemoryBuffer> object_buffer;  // Compiled relocatable ELF .o
  std::string module_id;
  std::string source_file;
  uint32_t symbol_count = 0;
  std::vector<std::pair<std::string, std::string>> trampoline_bindings;
  std::vector<std::pair<uint32_t, std::string>> ctors;
};

// Lock-free, content-addressed persistent disk object cache safely shared across all
// Chromium subprocesses (browser, renderer, gpu, utility, zygote) via atomic temp+rename.
//
// Cache key incorporates:
//   (bitcode_sha256, sub_module_index, target_cpu, opt tag, ir::kObjectCacheAbiSalt)
// Each cache entry stores TWO files:
//   <dir>/<key[0..1]>/<key>.o     — address-independent compiled ELF object
//   <dir>/<key[0..1]>/<key>.meta  — serialized ModuleMetadataExtract sidecar
//
// Warm hits skip bitcode parsing, IR passes, and X86 CodeGen completely while preserving
// full MetadataStore provenance, type schemas, globals, vtables, and trampoline bindings!
class ObjectCache {
 public:
  ObjectCache(std::string cache_dir, bool enabled = true);
  ~ObjectCache() = default;

  bool isEnabled() const { return enabled_; }
  const std::string& cacheDir() const { return cache_dir_; }

  static std::string computeKey(std::string_view bitcode_sha256,
                                uint32_t sub_module_index,
                                std::string_view target_cpu,
                                uint8_t codegen_opt_level);
  static std::string computeKeyForTag(std::string_view bitcode_sha256,
                                      uint32_t sub_module_index,
                                      std::string_view target_cpu,
                                      std::string_view opt_tag);

  // True if `<key>.o` exists (store() publishes it last, after `<key>.meta`).
  bool contains(std::string_view cache_key) const;

  // Returns CachedObjectBundle if both `<key>.o` and `<key>.meta` exist and parse cleanly.
  std::optional<CachedObjectBundle> lookup(std::string_view cache_key) const;

  // Fast warm-boot lookup: reads `<key>.o` and scans `<key>.meta` skipping provenance/
  // symbols/types via length-prefix jumps (zero allocations) to extract only module_id,
  // source_file, symbol_count, trampoline_bindings, and ctors.
  std::optional<CachedBindingsBundle> lookupFast(std::string_view cache_key) const;

  // Deserializes only the full `<key>.meta` sidecar (used for on-demand lazy hydration).
  std::optional<hotswap::ModuleMetadataExtract> lookupMetadataOnly(
      std::string_view cache_key) const;

  // Atomically writes `<key>.meta` then `<key>.o` using PID+tid temp files + rename().
  Error store(std::string_view cache_key,
              const void* obj_data,
              size_t obj_size,
              const hotswap::ModuleMetadataExtract& metadata) const;

  uint64_t hits() const { return hits_; }
  uint64_t misses() const { return misses_; }

 private:
  std::string objectPathForKey(std::string_view key) const;
  std::string metaPathForKey(std::string_view key) const;

  std::string cache_dir_;
  bool enabled_ = true;
  mutable uint64_t hits_ = 0;
  mutable uint64_t misses_ = 0;
};

}  // namespace llvmvm::jit
