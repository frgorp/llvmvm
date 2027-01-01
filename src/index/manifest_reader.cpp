#include "llvmvm/index/manifest_reader.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_set>

#include "llvmvm/core/util.h"

namespace llvmvm::index {

namespace {

inline bool isPowerOfTwo32(uint32_t v) {
  return v != 0 && (v & (v - 1)) == 0;
}

inline bool rangeValid(uint64_t total_size,
                       uint64_t offset,
                       uint64_t count,
                       uint64_t elem_size) {
  if (elem_size > 0 && count > (UINT64_MAX / elem_size)) return false;
  uint64_t bytes = count * elem_size;
  if (offset > total_size) return false;
  return bytes <= total_size - offset;
}

inline uint64_t manifestSymbolHash(std::string_view name) {
  uint64_t h = xxhash64(name);
  return h == 0 ? 1 : h;
}

inline char asciiToLower(char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool containsCaseInsensitive(std::string_view haystack, std::string_view lower_needle) {
  if (lower_needle.empty()) return true;
  if (haystack.size() < lower_needle.size()) return false;
  const size_t limit = haystack.size() - lower_needle.size();
  const char first = lower_needle[0];
  for (size_t i = 0; i <= limit; ++i) {
    if (asciiToLower(haystack[i]) != first) continue;
    bool match = true;
    for (size_t j = 1; j < lower_needle.size(); ++j) {
      if (asciiToLower(haystack[i + j]) != lower_needle[j]) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

}  // namespace

ManifestReader::~ManifestReader() { close(); }

Error ManifestReader::open(const std::string& manifest_path) {
  close();

  int fd = ::open(manifest_path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    return Error::make(ErrorCode::IOError,
                       "Failed to open manifest '" + manifest_path + "': " +
                           std::strerror(errno));
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    int err = errno;
    ::close(fd);
    return Error::make(ErrorCode::IOError,
                       "Failed to stat manifest '" + manifest_path + "': " +
                           std::strerror(err));
  }
  if (!S_ISREG(st.st_mode)) {
    ::close(fd);
    return Error::make(ErrorCode::InvalidArgument,
                       "Manifest path is not a regular file: " + manifest_path);
  }
  if (static_cast<uint64_t>(st.st_size) < sizeof(ManifestHeader)) {
    ::close(fd);
    return Error::make(ErrorCode::ParseError,
                       "Manifest file too small: " + manifest_path);
  }

  size_t map_size = static_cast<size_t>(st.st_size);
  void* ptr = ::mmap(nullptr, map_size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (ptr == MAP_FAILED) {
    int err = errno;
    ::close(fd);
    return Error::make(ErrorCode::IOError,
                       "Failed to mmap manifest '" + manifest_path + "': " +
                           std::strerror(err));
  }

  ::close(fd);  // The mapping owns the backing file independently of its descriptor.
  mapped_data_ = static_cast<const uint8_t*>(ptr);
  mapped_size_ = map_size;
  header_ = reinterpret_cast<const ManifestHeader*>(mapped_data_);

  // Copy header locally to avoid misaligned access on packed struct.
  ManifestHeader hdr {};
  std::memcpy(&hdr, mapped_data_, sizeof(hdr));

  if (std::memcmp(hdr.magic, kManifestMagic, sizeof(kManifestMagic)) != 0) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Invalid manifest magic in '" + manifest_path + "'");
  }
  if (hdr.version != kManifestVersion) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Unsupported manifest version " + std::to_string(hdr.version) +
                           " (expected " + std::to_string(kManifestVersion) + ")");
  }

  if (!rangeValid(mapped_size_, hdr.string_table_offset, hdr.string_table_size, 1) ||
      !rangeValid(mapped_size_, hdr.modules_offset, hdr.module_count, sizeof(ManifestModuleEntry)) ||
      !rangeValid(mapped_size_, hdr.sym_table_offset, hdr.sym_table_capacity, sizeof(ManifestSymbolEntry)) ||
      !rangeValid(mapped_size_, hdr.ctors_offset, hdr.ctor_count, sizeof(ManifestCtorEntry)) ||
      !rangeValid(mapped_size_, hdr.ext_libs_offset, hdr.ext_lib_count, sizeof(ManifestStrEntry)) ||
      !rangeValid(mapped_size_, hdr.rpaths_offset, hdr.rpath_count, sizeof(ManifestStrEntry)) ||
      !rangeValid(mapped_size_, hdr.custom_sections_offset, hdr.custom_section_count, sizeof(ManifestCustomSectionEntry)) ||
      !rangeValid(mapped_size_, hdr.native_tls_syms_offset, hdr.native_tls_sym_count, sizeof(ManifestStrEntry))) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Manifest section table bounds exceed file size in '" + manifest_path + "'");
  }

  if (hdr.string_table_size == 0 ||
      mapped_data_[hdr.string_table_offset] != '\0' ||
      mapped_data_[hdr.string_table_offset + hdr.string_table_size - 1] != '\0') {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Manifest string table is malformed or not null-terminated");
  }

  if (hdr.sym_count > 0 &&
      (!isPowerOfTwo32(hdr.sym_table_capacity) || hdr.sym_count > hdr.sym_table_capacity)) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Manifest symbol table capacity is invalid");
  }
  if (hdr.sym_table_capacity > 0 && !isPowerOfTwo32(hdr.sym_table_capacity)) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Manifest symbol table capacity is not a power of 2");
  }

  if (hdr.base_dir_str_off >= hdr.string_table_size ||
      hdr.entry_sym_str_off >= hdr.string_table_size) {
    close();
    return Error::make(ErrorCode::ParseError,
                       "Manifest header string offset out of bounds");
  }

  return Error::success();
}

void ManifestReader::close() {
  if (mapped_data_ != nullptr && mapped_size_ > 0) {
    ::munmap(const_cast<uint8_t*>(mapped_data_), mapped_size_);
  }
  mapped_data_ = nullptr;
  mapped_size_ = 0;
  header_ = nullptr;
}

std::string_view ManifestReader::getString(uint32_t offset) const {
  if (!header_ || offset >= header_->string_table_size) return {};
  const char* str = reinterpret_cast<const char*>(
      mapped_data_ + header_->string_table_offset + offset);
  // String table end is validated to be '\0' during open(), so strlen is bounded.
  return std::string_view(str);
}

std::optional<SymbolLookupResult> ManifestReader::lookupSymbol(std::string_view name) const {
  if (!header_ || name.empty() || header_->sym_table_capacity == 0) {
    return std::nullopt;
  }

  const uint32_t cap = header_->sym_table_capacity;
  const uint32_t mask = cap - 1;
  const uint64_t h = manifestSymbolHash(name);
  const uint8_t* base = mapped_data_ + header_->sym_table_offset;

  uint32_t idx = static_cast<uint32_t>(h) & mask;
  for (uint32_t probe = 0; probe < cap; ++probe) {
    ManifestSymbolEntry entry {};
    std::memcpy(&entry, base + static_cast<size_t>(idx) * sizeof(ManifestSymbolEntry), sizeof(entry));
    if (entry.name_hash == 0) {
      return std::nullopt;
    }
    if (entry.name_hash == h) {
      std::string_view sym_name = getString(entry.name_str_off);
      if (sym_name == name) {
        SymbolLookupResult res;
        res.name = sym_name;
        res.module_id = entry.module_id;
        res.flags = entry.flags;
        res.linkage = static_cast<LinkageKind>(entry.linkage);
        res.kind = static_cast<SymbolKind>(entry.kind);
        return res;
      }
    }
    idx = (idx + 1) & mask;
  }
  return std::nullopt;
}

std::optional<ModuleDescriptor> ManifestReader::getModule(ModuleId id) const {
  if (!header_ || id >= header_->module_count) return std::nullopt;

  ManifestModuleEntry e {};
  std::memcpy(&e,
              mapped_data_ + header_->modules_offset +
                  static_cast<size_t>(id) * sizeof(ManifestModuleEntry),
              sizeof(e));

  ModuleDescriptor desc;
  desc.module_id = e.module_id;
  desc.canonical_id = std::string(getString(e.canonical_id_str_off));
  desc.file_path = std::string(getString(e.file_path_str_off));
  desc.member_name = std::string(getString(e.member_name_str_off));
  desc.member_offset = e.member_offset;
  desc.member_size = e.member_size;
  desc.sub_module_index = e.sub_module_index;
  desc.kind = static_cast<ManifestModuleKind>(e.kind);
  desc.flags = e.flags;
  desc.link_order = e.link_order;
  desc.content_sha256_hex = bytesToHex(e.content_sha256, sizeof(e.content_sha256));
  return desc;
}

std::optional<ModuleId> ManifestReader::findModuleByCanonicalId(
    std::string_view canonical_id) const {
  if (!header_ || canonical_id.empty()) return std::nullopt;
  const uint8_t* base = mapped_data_ + header_->modules_offset;
  const uint32_t count = header_->module_count;
  for (uint32_t i = 0; i < count; ++i) {
    ManifestModuleEntry e {};
    std::memcpy(&e, base + static_cast<size_t>(i) * sizeof(ManifestModuleEntry), sizeof(e));
    if (getString(e.canonical_id_str_off) == canonical_id) {
      return e.module_id;
    }
  }
  return std::nullopt;
}

std::optional<ModuleId> ManifestReader::findModuleByFilePath(
    std::string_view file_path,
    uint32_t sub_module_index) const {
  if (!header_ || file_path.empty()) return std::nullopt;

  const std::string norm_query = util::normalizePath(file_path);
  const std::string rel_query = util::makeRelativeIfUnder(baseDir(), norm_query);
  const uint8_t* base = mapped_data_ + header_->modules_offset;
  const uint32_t count = header_->module_count;

  for (uint32_t i = 0; i < count; ++i) {
    ManifestModuleEntry e {};
    std::memcpy(&e, base + static_cast<size_t>(i) * sizeof(ManifestModuleEntry), sizeof(e));
    if (e.sub_module_index != sub_module_index) continue;
    std::string_view stored = getString(e.file_path_str_off);
    if (stored == file_path || stored == norm_query || stored == rel_query) {
      return e.module_id;
    }
  }
  return std::nullopt;
}

uint32_t ManifestReader::moduleCount() const {
  return header_ ? header_->module_count : 0;
}

uint32_t ManifestReader::symbolCount() const {
  return header_ ? header_->sym_count : 0;
}

std::string_view ManifestReader::baseDir() const {
  return header_ ? getString(header_->base_dir_str_off) : std::string_view{};
}

std::string_view ManifestReader::entrySymbol() const {
  if (!header_) return "main";
  std::string_view s = getString(header_->entry_sym_str_off);
  return s.empty() ? std::string_view("main") : s;
}

std::vector<ManifestCtorEntry> ManifestReader::getConstructors() const {
  std::vector<ManifestCtorEntry> out;
  if (!header_ || header_->ctor_count == 0) return out;
  out.resize(header_->ctor_count);
  std::memcpy(out.data(),
              mapped_data_ + header_->ctors_offset,
              static_cast<size_t>(header_->ctor_count) * sizeof(ManifestCtorEntry));
  return out;
}

std::vector<std::string> ManifestReader::getExternalLibs() const {
  std::vector<std::string> out;
  if (!header_ || header_->ext_lib_count == 0) return out;
  out.reserve(header_->ext_lib_count);
  const uint8_t* base = mapped_data_ + header_->ext_libs_offset;
  for (uint32_t i = 0; i < header_->ext_lib_count; ++i) {
    ManifestStrEntry e {};
    std::memcpy(&e, base + static_cast<size_t>(i) * sizeof(ManifestStrEntry), sizeof(e));
    out.emplace_back(getString(e.str_off));
  }
  return out;
}

std::vector<std::string> ManifestReader::getRPaths() const {
  std::vector<std::string> out;
  if (!header_ || header_->rpath_count == 0) return out;
  out.reserve(header_->rpath_count);
  const uint8_t* base = mapped_data_ + header_->rpaths_offset;
  for (uint32_t i = 0; i < header_->rpath_count; ++i) {
    ManifestStrEntry e {};
    std::memcpy(&e, base + static_cast<size_t>(i) * sizeof(ManifestStrEntry), sizeof(e));
    out.emplace_back(getString(e.str_off));
  }
  return out;
}

std::vector<ModuleId> ManifestReader::getCustomSectionModules(
    std::string_view section_name) const {
  std::vector<ModuleId> out;
  if (!header_ || header_->custom_section_count == 0 || section_name.empty()) return out;
  const uint8_t* base = mapped_data_ + header_->custom_sections_offset;
  for (uint32_t i = 0; i < header_->custom_section_count; ++i) {
    ManifestCustomSectionEntry e {};
    std::memcpy(&e,
                base + static_cast<size_t>(i) * sizeof(ManifestCustomSectionEntry),
                sizeof(e));
    if (getString(e.section_name_str_off) == section_name) {
      out.push_back(e.module_id);
    }
  }
  return out;
}

std::vector<std::string> ManifestReader::getCustomSectionNames() const {
  std::vector<std::string> out;
  if (!header_ || header_->custom_section_count == 0) return out;
  std::unordered_set<std::string_view> seen;
  const uint8_t* base = mapped_data_ + header_->custom_sections_offset;
  for (uint32_t i = 0; i < header_->custom_section_count; ++i) {
    ManifestCustomSectionEntry e {};
    std::memcpy(&e,
                base + static_cast<size_t>(i) * sizeof(ManifestCustomSectionEntry),
                sizeof(e));
    std::string_view name = getString(e.section_name_str_off);
    if (!name.empty() && seen.insert(name).second) {
      out.emplace_back(name);
    }
  }
  return out;
}

std::unordered_set<std::string> ManifestReader::getNativeTlsSymbols() const {
  std::unordered_set<std::string> out;
  if (!header_ || header_->native_tls_sym_count == 0) return out;
  out.reserve(header_->native_tls_sym_count);
  const uint8_t* base = mapped_data_ + header_->native_tls_syms_offset;
  for (uint32_t i = 0; i < header_->native_tls_sym_count; ++i) {
    ManifestStrEntry e {};
    std::memcpy(&e, base + static_cast<size_t>(i) * sizeof(ManifestStrEntry), sizeof(e));
    std::string_view s = getString(e.str_off);
    if (!s.empty()) out.emplace(s);
  }
  return out;
}

void ManifestReader::forEachSymbol(
    const std::function<void(std::string_view name, ModuleId mod_id, SymbolKind kind)>& fn) const {
  if (!header_ || !fn || header_->sym_table_capacity == 0 || header_->sym_count == 0) return;
  const uint32_t cap = header_->sym_table_capacity;
  const uint8_t* base = mapped_data_ + header_->sym_table_offset;
  for (uint32_t i = 0; i < cap; ++i) {
    ManifestSymbolEntry entry {};
    std::memcpy(&entry, base + static_cast<size_t>(i) * sizeof(ManifestSymbolEntry), sizeof(entry));
    if (entry.name_hash == 0) continue;
    fn(getString(entry.name_str_off), entry.module_id, static_cast<SymbolKind>(entry.kind));
  }
}

std::unordered_set<ModuleId> ManifestReader::collectModulesMatchingPatterns(
    const std::unordered_set<ModuleId>& candidate_mods,
    const std::vector<std::string>& needles) const {
  std::unordered_set<ModuleId> matched;
  if (!header_ || candidate_mods.empty() || needles.empty() ||
      header_->sym_table_capacity == 0 || header_->sym_count == 0) {
    return matched;
  }

  std::vector<std::string> lower_needles;
  lower_needles.reserve(needles.size());
  for (const auto& n : needles) {
    if (n.empty()) continue;
    std::string ln;
    ln.reserve(n.size());
    for (char c : n) ln.push_back(asciiToLower(c));
    lower_needles.push_back(std::move(ln));
  }
  if (lower_needles.empty()) return matched;

  const uint32_t cap = header_->sym_table_capacity;
  const uint8_t* base = mapped_data_ + header_->sym_table_offset;
  for (uint32_t i = 0; i < cap; ++i) {
    ManifestSymbolEntry entry {};
    std::memcpy(&entry, base + static_cast<size_t>(i) * sizeof(ManifestSymbolEntry), sizeof(entry));
    if (entry.name_hash == 0) continue;
    if (matched.count(entry.module_id) != 0) continue;
    if (candidate_mods.count(entry.module_id) == 0) continue;

    std::string_view sym_name = getString(entry.name_str_off);
    for (const auto& ln : lower_needles) {
      if (containsCaseInsensitive(sym_name, ln)) {
        matched.insert(entry.module_id);
        if (matched.size() == candidate_mods.size()) return matched;
        break;
      }
    }
  }
  return matched;
}

}  // namespace llvmvm::index
