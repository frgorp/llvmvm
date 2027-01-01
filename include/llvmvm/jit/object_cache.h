#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/metadata_store.h"

namespace llvm {
class MemoryBuffer;
}

namespace llvmvm::jit {

struct CachedObjectBundle {
  std::unique_ptr<llvm::MemoryBuffer> object_buffer;  // Compiled relocatable ELF .o
  hotswap::ModuleMetadataExtract metadata;            // Companion `.meta` sidecar
};

// Lock-free, content-addressed persistent disk object cache safely shared across all
// Chromium subprocesses (browser, renderer, gpu, utility, zygote) via atomic temp+rename.
//
// Cache key incorporates:
//   (bitcode_sha256, sub_module_index, target_cpu, codegen_opt_level, ir::kObjectCacheAbiSalt)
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

  // Returns CachedObjectBundle if both `<key>.o` and `<key>.meta` exist and parse cleanly.
  std::optional<CachedObjectBundle> lookup(std::string_view cache_key) const;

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
