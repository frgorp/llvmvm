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
  std::string payload;
  payload.reserve(bitcode_sha256.size() + target_cpu.size() +
                  ir::kObjectCacheAbiSalt.size() + 32);
  payload.append(bitcode_sha256);
  payload.push_back('|');
  payload.append(std::to_string(sub_module_index));
  payload.push_back('|');
  payload.append(target_cpu);
  payload.push_back('|');
  payload.append(std::to_string(codegen_opt_level));
  payload.push_back('|');
  payload.append(ir::kObjectCacheAbiSalt);
  return sha256HexLocal(payload);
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
  auto obj_buf_or_ec = llvm::MemoryBuffer::getFile(obj_path);
  if (!obj_buf_or_ec) {
    __atomic_fetch_add(&misses_, 1, __ATOMIC_RELAXED);
    return std::nullopt;
  }

  auto meta_buf_or_ec = llvm::MemoryBuffer::getFile(meta_path);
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
