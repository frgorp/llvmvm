#include "llvmvm/jit/object_cache.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>

#include "llvmvm/ir/passes.h"

namespace llvmvm::jit {

namespace {

std::atomic<uint64_t> g_tmp_seq{0};

std::string sha256HexLocal(std::string_view payload) {
  auto digest = llvm::SHA256::hash(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(payload.data()),
                              payload.size()));
  return llvm::toHex(digest, /*LowerCase=*/true);
}

Error atomicWriteFile(const std::string& target_path,
                      const void* data,
                      size_t size) {
  std::filesystem::path target(target_path);
  std::error_code ec;
  std::filesystem::create_directories(target.parent_path(), ec);
  if (ec) {
    return Error::make(ErrorCode::IOError,
                       "ObjectCache: failed to create directory '" +
                           target.parent_path().string() + "': " + ec.message());
  }

  const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const auto tid_hash = std::hash<std::thread::id>{}(std::this_thread::get_id());
  std::string tmp_path = target_path + ".tmp." + std::to_string(::getpid()) +
                         "." + std::to_string(tid_hash) + "." +
                         std::to_string(seq);

  int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    return Error::make(ErrorCode::IOError,
                       "ObjectCache: failed to open temp file '" + tmp_path +
                           "': " + std::strerror(errno));
  }

  const auto* p = static_cast<const uint8_t*>(data);
  size_t remaining = size;
  while (remaining > 0) {
    ssize_t n = ::write(fd, p, remaining);
    if (n < 0) {
      if (errno == EINTR) continue;
      int saved = errno;
      ::close(fd);
      ::unlink(tmp_path.c_str());
      return Error::make(ErrorCode::IOError,
                         "ObjectCache: write failed on '" + tmp_path +
                             "': " + std::strerror(saved));
    }
    p += n;
    remaining -= static_cast<size_t>(n);
  }

  if (::close(fd) != 0) {
    int saved = errno;
    ::unlink(tmp_path.c_str());
    return Error::make(ErrorCode::IOError,
                       "ObjectCache: close failed on '" + tmp_path +
                           "': " + std::strerror(saved));
  }

  if (::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
    int saved = errno;
    ::unlink(tmp_path.c_str());
    return Error::make(ErrorCode::IOError,
                       "ObjectCache: rename '" + tmp_path + "' -> '" +
                           target_path + "' failed: " + std::strerror(saved));
  }

  return Error::success();
}

}  // namespace

ObjectCache::ObjectCache(std::string cache_dir, bool enabled)
    : cache_dir_(std::move(cache_dir)), enabled_(enabled) {}

std::string ObjectCache::computeKey(std::string_view bitcode_sha256,
                                    uint32_t sub_module_index,
                                    std::string_view target_cpu,
                                    uint8_t codegen_opt_level) {
  return computeKeyForTag(bitcode_sha256, sub_module_index, target_cpu,
                          std::to_string(codegen_opt_level));
}

std::string ObjectCache::computeKeyForTag(std::string_view bitcode_sha256,
                                          uint32_t sub_module_index,
                                          std::string_view target_cpu,
                                          std::string_view opt_tag) {
  std::string payload;
  payload.reserve(bitcode_sha256.size() + target_cpu.size() + opt_tag.size() +
                  ir::kObjectCacheAbiSalt.size() + 32);
  payload.append(bitcode_sha256);
  payload.push_back('|');
  payload.append(std::to_string(sub_module_index));
  payload.push_back('|');
  payload.append(target_cpu);
  payload.push_back('|');
  payload.append(opt_tag);
  payload.push_back('|');
  payload.append(ir::kObjectCacheAbiSalt);
  return sha256HexLocal(payload);
}

bool ObjectCache::contains(std::string_view cache_key) const {
  return enabled_ && !cache_dir_.empty() && cache_key.size() >= 4 &&
         ::access(objectPathForKey(cache_key).c_str(), R_OK) == 0;
}

std::optional<CachedObjectBundle> ObjectCache::lookup(
    std::string_view cache_key) const {
  if (!enabled_ || cache_dir_.empty() || cache_key.size() < 4) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  const std::string obj_path = objectPathForKey(cache_key);
  const std::string meta_path = metaPathForKey(cache_key);

  // Read .o first (since store() atomically publishes .meta before .o).
  auto obj_buf_or_ec = llvm::MemoryBuffer::getFile(
      obj_path, /*IsText=*/false, /*RequiresNullTerminator=*/false,
      /*IsVolatile=*/true);
  if (!obj_buf_or_ec) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  auto meta_buf_or_ec = llvm::MemoryBuffer::getFile(
      meta_path, /*IsText=*/false, /*RequiresNullTerminator=*/false,
      /*IsVolatile=*/true);
  if (!meta_buf_or_ec) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  auto meta_res = hotswap::MetadataStore::deserializeExtract(
      (*meta_buf_or_ec)->getBuffer());
  if (!meta_res.ok()) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  __atomic_fetch_add(&hits_, 1, __ATOMIC_RELAXED);
  CachedObjectBundle bundle;
  bundle.object_buffer = std::move(*obj_buf_or_ec);
  bundle.metadata = std::move(meta_res.value());
  return bundle;
}

namespace {

// Zero-allocation skip-reader for `LVMETA01` v1 sidecars: skips provenance, symbols,
// and type schemas with `pos += len` jumps and materializes only module_id, source_file,
// symbol_count, trampoline_bindings, and ctors.
bool parseMetaBindingsFast(llvm::StringRef data, CachedBindingsBundle& out) {
  constexpr size_t kMaxVec = 10'000'000;
  size_t pos = 0;
  const size_t n = data.size();
  const char* p = data.data();

  auto skip = [&](size_t bytes) -> bool {
    if (bytes > n - pos) return false;
    pos += bytes;
    return true;
  };
  auto readU8 = [&](uint8_t& v) -> bool {
    if (1 > n - pos) return false;
    v = static_cast<uint8_t>(p[pos++]);
    return true;
  };
  auto readU32 = [&](uint32_t& v) -> bool {
    if (4 > n - pos) return false;
    std::memcpy(&v, p + pos, 4);
    pos += 4;
    return true;
  };
  auto readStr = [&](std::string& s) -> bool {
    uint32_t len = 0;
    if (!readU32(len) || len > n - pos) return false;
    s.assign(p + pos, len);
    pos += len;
    return true;
  };
  auto skipStr = [&]() -> bool {
    uint32_t len = 0;
    return readU32(len) && skip(len);
  };
  auto skipStrVec = [&]() -> bool {
    uint32_t count = 0;
    if (!readU32(count) || count > kMaxVec) return false;
    for (uint32_t i = 0; i < count; ++i) {
      if (!skipStr()) return false;
    }
    return true;
  };

  if (n < 12 || std::memcmp(p, "LVMETA01", 8) != 0) return false;
  pos = 8;
  uint32_t ver = 0;
  if (!readU32(ver) || ver != 1) return false;

  // Provenance
  if (!readStr(out.module_id) || !readStr(out.source_file) ||
      !skipStrVec() ||  // included_headers
      !skipStr() ||     // producer
      !skipStr() ||     // bitcode_sha256
      !skipStr() ||     // compile_command
      !skip(4) ||       // generation
      !skipStrVec() ||  // defined_symbols
      !skipStrVec()) {  // referenced_symbols
    return false;
  }
  uint32_t inline_count = 0;
  if (!readU32(inline_count) || inline_count > kMaxVec) return false;
  for (uint32_t i = 0; i < inline_count; ++i) {
    if (!skipStr() || !skipStrVec()) return false;
  }

  // Symbols
  uint32_t sym_count = 0;
  if (!readU32(sym_count) || sym_count > kMaxVec) return false;
  out.symbol_count = sym_count;
  for (uint32_t i = 0; i < sym_count; ++i) {
    if (!skipStr() || !skipStr() || !skipStr()) return false;  // mangled, demangled, mod_id
    // kind(1) + linkage(1) + generation(4) + tier(1) + size(8) + align(4) = 19 bytes
    if (!skip(19)) return false;
    uint8_t flags = 0;
    if (!readU8(flags)) return false;
    if (!skipStr()) return false;  // type_fingerprint
    if (flags & (1u << 4)) {       // fn_sig
      // calling_conv(4) + is_vararg(1)
      if (!skip(5) || !skipStr() || !skipStrVec()) return false;
    }
    if (!skipStrVec() || !skipStr() || !skip(4)) return false;  // vtable_slots, source_file, line
  }

  // TypeSchemas
  uint32_t type_count = 0;
  if (!readU32(type_count) || type_count > kMaxVec) return false;
  for (uint32_t i = 0; i < type_count; ++i) {
    // type_name, size(8), align(4), from_dwarf(1), layout_hash
    if (!skipStr() || !skip(13) || !skipStr()) return false;
    uint32_t field_count = 0;
    if (!readU32(field_count) || field_count > kMaxVec) return false;
    for (uint32_t f = 0; f < field_count; ++f) {
      // name, offset_bits(8), size_bits(8), type_fingerprint
      if (!skipStr() || !skip(16) || !skipStr()) return false;
    }
  }

  // Trampoline bindings
  uint32_t tb_count = 0;
  if (!readU32(tb_count) || tb_count > kMaxVec) return false;
  out.trampoline_bindings.reserve(tb_count);
  for (uint32_t i = 0; i < tb_count; ++i) {
    std::string canon, body;
    if (!readStr(canon) || !readStr(body)) return false;
    out.trampoline_bindings.emplace_back(std::move(canon), std::move(body));
  }

  // Constructors
  uint32_t ctor_count = 0;
  if (!readU32(ctor_count) || ctor_count > kMaxVec) return false;
  out.ctors.reserve(ctor_count);
  for (uint32_t i = 0; i < ctor_count; ++i) {
    uint32_t prio = 0;
    std::string fn;
    if (!readU32(prio) || !readStr(fn)) return false;
    out.ctors.emplace_back(prio, std::move(fn));
  }

  return true;
}

}  // namespace

std::optional<CachedBindingsBundle> ObjectCache::lookupFast(
    std::string_view cache_key) const {
  if (!enabled_ || cache_dir_.empty() || cache_key.size() < 4) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  const std::string obj_path = objectPathForKey(cache_key);
  const std::string meta_path = metaPathForKey(cache_key);

  auto obj_buf_or_ec = llvm::MemoryBuffer::getFile(
      obj_path, /*IsText=*/false, /*RequiresNullTerminator=*/false,
      /*IsVolatile=*/true);
  if (!obj_buf_or_ec) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  auto meta_buf_or_ec = llvm::MemoryBuffer::getFile(
      meta_path, /*IsText=*/false, /*RequiresNullTerminator=*/false,
      /*IsVolatile=*/true);
  if (!meta_buf_or_ec) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  CachedBindingsBundle bundle;
  if (!parseMetaBindingsFast((*meta_buf_or_ec)->getBuffer(), bundle)) {
    // Fallback to full deserializer (e.g. newer `.meta` version).
    auto meta_res = hotswap::MetadataStore::deserializeExtract(
        (*meta_buf_or_ec)->getBuffer());
    if (!meta_res.ok()) {
      __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
      return std::nullopt;
    }
    auto& m = meta_res.value();
    bundle.module_id = std::move(m.provenance.module_id);
    bundle.source_file = std::move(m.provenance.source_file);
    bundle.symbol_count = static_cast<uint32_t>(m.symbols.size());
    bundle.trampoline_bindings = std::move(m.trampoline_bindings);
    bundle.ctors = std::move(m.ctors);
  }

  __atomic_fetch_add(&hits_, 1, __ATOMIC_RELAXED);
  bundle.object_buffer = std::move(*obj_buf_or_ec);
  return bundle;
}

std::optional<hotswap::ModuleMetadataExtract> ObjectCache::lookupMetadataOnly(
    std::string_view cache_key) const {
  if (!enabled_ || cache_dir_.empty() || cache_key.size() < 4) {
    return std::nullopt;
  }
  auto meta_buf_or_ec = llvm::MemoryBuffer::getFile(metaPathForKey(cache_key));
  if (!meta_buf_or_ec) return std::nullopt;
  auto meta_res = hotswap::MetadataStore::deserializeExtract(
      (*meta_buf_or_ec)->getBuffer());
  if (!meta_res.ok()) return std::nullopt;
  return std::move(meta_res.value());
}

Error ObjectCache::store(std::string_view cache_key,
                         const void* obj_data,
                         size_t obj_size,
                         const hotswap::ModuleMetadataExtract& metadata) const {
  if (!enabled_ || cache_dir_.empty() || cache_key.size() < 4) {
    return Error::success();
  }
  if (!obj_data || obj_size == 0) {
    return Error::make(ErrorCode::InvalidArgument,
                       "ObjectCache::store: empty object buffer");
  }

  auto meta_bytes_res = hotswap::MetadataStore::serializeExtract(metadata);
  if (!meta_bytes_res.ok()) {
    // Do not poison cache with an .o lacking a readable .meta sidecar.
    return meta_bytes_res.error();
  }

  // Publish .meta BEFORE .o so any concurrent reader observing .o is guaranteed
  // to find a complete, valid .meta sidecar.
  const std::string& meta_bytes = meta_bytes_res.value();
  if (auto err = atomicWriteFile(metaPathForKey(cache_key), meta_bytes.data(),
                                 meta_bytes.size());
      err) {
    return err;
  }
  if (auto err = atomicWriteFile(objectPathForKey(cache_key), obj_data, obj_size);
      err) {
    return err;
  }
  return Error::success();
}

std::string ObjectCache::objectPathForKey(std::string_view key) const {
  return cache_dir_ + "/" + std::string(key.substr(0, 2)) + "/" +
         std::string(key) + ".o";
}

std::string ObjectCache::metaPathForKey(std::string_view key) const {
  return cache_dir_ + "/" + std::string(key.substr(0, 2)) + "/" +
         std::string(key) + ".meta";
}

}  // namespace llvmvm::jit
