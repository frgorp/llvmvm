#include "llvmvm/hotswap/metadata_store.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>
#include <unordered_set>

#include "llvmvm/hotswap/json_util.h"

namespace llvmvm::hotswap {

namespace {

// Self-contained FIPS 180-4 SHA-256 so TypeSchema layout hashes are always cryptographic
// and deterministic independent of other compilation units.
class Sha256 {
 public:
  void update(const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    total_bits_ += static_cast<uint64_t>(len) * 8;
    while (len > 0) {
      size_t take = std::min(len, 64 - buf_len_);
      std::memcpy(buf_ + buf_len_, p, take);
      buf_len_ += take;
      p += take;
      len -= take;
      if (buf_len_ == 64) {
        compress(buf_);
        buf_len_ = 0;
      }
    }
  }

  void updateStr(std::string_view sv) { update(sv.data(), sv.size()); }

  void updateU64(uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    update(b, 8);
  }

  std::string finalHex() {
    uint8_t pad = 0x80;
    update(&pad, 1);
    uint8_t zero = 0x00;
    while (buf_len_ != 56) update(&zero, 1);
    uint8_t len_be[8];
    uint64_t bits = total_bits_ - 8;  // exclude padding bytes we added via update()
    // Recompute accurately using tracked msg_bits_ instead:
    bits = msg_bits_;
    for (int i = 0; i < 8; ++i) {
      len_be[7 - i] = static_cast<uint8_t>((bits >> (i * 8)) & 0xFF);
    }
    std::memcpy(buf_ + 56, len_be, 8);
    compress(buf_);
    buf_len_ = 0;

    char hex[65];
    for (int i = 0; i < 8; ++i) {
      std::snprintf(hex + i * 8, 9, "%08x", state_[i]);
    }
    hex[64] = '\0';
    return std::string(hex, 64);
  }

  void feed(const void* data, size_t len) {
    msg_bits_ += static_cast<uint64_t>(len) * 8;
    update(data, len);
  }
  void feedStr(std::string_view sv) { feed(sv.data(), sv.size()); }
  void feedU64(uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    feed(b, 8);
  }

 private:
  static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

  void compress(const uint8_t block[64]) {
    static constexpr uint32_t K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};

    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
             (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
             static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
    uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
      uint32_t ch = (e & f) ^ ((~e) & g);
      uint32_t t1 = h + S1 + ch + K[i] + w[i];
      uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
      uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
      uint32_t t2 = S0 + maj;
      h = g; g = f; f = e; e = d + t1;
      d = c; c = b; b = a; a = t1 + t2;
    }
    state_[0] += a; state_[1] += b; state_[2] += c; state_[3] += d;
    state_[4] += e; state_[5] += f; state_[6] += g; state_[7] += h;
  }

  uint32_t state_[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  uint8_t buf_[64] = {};
  size_t buf_len_ = 0;
  uint64_t total_bits_ = 0;
  uint64_t msg_bits_ = 0;
};

const char* symbolKindToStr(SymbolKind k) {
  switch (k) {
    case SymbolKind::Function: return "function";
    case SymbolKind::GlobalVar: return "global_var";
    case SymbolKind::GlobalConst: return "global_const";
    case SymbolKind::VTable: return "vtable";
    case SymbolKind::TypeInfo: return "type_info";
    case SymbolKind::TLS: return "tls";
    case SymbolKind::Alias: return "alias";
    case SymbolKind::Unknown:
    default: return "unknown";
  }
}

const char* linkageKindToStr(LinkageKind l) {
  switch (l) {
    case LinkageKind::External: return "external";
    case LinkageKind::Weak: return "weak";
    case LinkageKind::LinkOnceODR: return "linkonce_odr";
    case LinkageKind::WeakODR: return "weak_odr";
    case LinkageKind::Common: return "common";
    case LinkageKind::Internal: return "internal";
    case LinkageKind::Private: return "private";
  }
  return "external";
}

const char* tierToStr(Tier t) {
  switch (t) {
    case Tier::Tier0Interp: return "tier0_interp";
    case Tier::Tier1Jit: return "tier1_jit";
    case Tier::NativeElf: return "native_elf";
  }
  return "tier1_jit";
}

bool isVTableSymbol(std::string_view name, SymbolKind kind) {
  return kind == SymbolKind::VTable || name.starts_with("_ZTV");
}

bool isTypeInfoSymbol(std::string_view name, SymbolKind kind) {
  return kind == SymbolKind::TypeInfo || name.starts_with("_ZTI") ||
         name.starts_with("_ZTS") || name.starts_with("_ZTT") ||
         name.starts_with("_ZTC");
}

// Splits an LLVM StructType numbered-collision suffix `.<digits>` if present.
// Returns `{base_name, true}` for `"foo::Bar.12"`, or `{name, false}` for `"foo::Bar"`
// or `"foo::Bar.base"`.
std::pair<std::string_view, bool> splitNumericSuffix(std::string_view name) {
  auto dot = name.rfind('.');
  if (dot == std::string_view::npos || dot == 0 || dot + 1 >= name.size()) {
    return {name, false};
  }
  for (size_t i = dot + 1; i < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9') return {name, false};
  }
  return {name.substr(0, dot), true};
}

bool isStaticLocalGuard(std::string_view name, bool flag) {
  return flag || name.starts_with("_ZGVZ");
}

bool isStaticLocalVar(std::string_view name) {
  return name.starts_with("_ZZ");
}

bool isNonFunctionVtableSlot(std::string_view slot) {
  return slot.empty() || slot == "0" || slot == "null" || slot == "<null>" ||
         slot.starts_with("offset:") || slot.starts_with("<offset:") ||
         slot.starts_with("<global:") || slot.starts_with("_ZTI");
}

// Identifies compiler-generated anonymous structs, LLVM per-module numbered collision
// suffixes (`*.123`), and bare standard-library template names emitted without `<...>`
// under Clang's `-gsimple-template-names` (used across Chromium).
bool isEphemeralOrTemplateCollisionType(std::string_view name, bool from_dwarf) {
  if (name.empty()) return true;
  if (name == "anon" || name.starts_with("anon.") ||
      name.find("::anon") != std::string_view::npos ||
      name.find("(anonymous") != std::string_view::npos ||
      name.find("(unnamed") != std::string_view::npos ||
      name.find("(lambda") != std::string_view::npos ||
      name.find("lambda$") != std::string_view::npos) {
    return true;
  }
  if (!from_dwarf) {
    // LLVMContext appends `.<digits>` when multiple distinct structs/template instantiations
    // share a name inside one module (e.g. `blink::Vector.5`, `anon.19`, `std::__Cr::pair.3`).
    if (splitNumericSuffix(name).second) return true;
    // Under `-g1 -gsimple-template-names`, C++ stdlib templates lose their `<...>` args
    // in LLVM StructType names (e.g. `std::__Cr::unique_ptr`, `std::__Cr::pair`).
    if ((name.starts_with("std::__Cr::") || name.starts_with("std::")) &&
        name.find('<') == std::string_view::npos) {
      return true;
    }
  }
  return false;
}

bool isPureVirtualSlot(std::string_view slot) {
  return slot == "__cxa_pure_virtual" || slot == "__cxa_deleted_virtual";
}

std::string_view basenameView(std::string_view p) {
  auto slash = p.rfind('/');
  return slash == std::string_view::npos ? p : p.substr(slash + 1);
}

std::string_view stripSubmoduleSuffix(std::string_view id) {
  auto hash = id.rfind('#');
  return hash == std::string_view::npos ? id : id.substr(0, hash);
}

std::string_view extractShortCppName(std::string_view demangled) {
  auto lparen = demangled.find('(');
  if (lparen != std::string_view::npos) demangled = demangled.substr(0, lparen);
  auto langle = demangled.find('<');
  if (langle != std::string_view::npos) demangled = demangled.substr(0, langle);
  auto colons = demangled.rfind("::");
  if (colons != std::string_view::npos) demangled = demangled.substr(colons + 2);
  auto space = demangled.rfind(' ');
  if (space != std::string_view::npos) demangled = demangled.substr(space + 1);
  return demangled;
}

void appendUniqueId(std::vector<uint32_t>& vec, uint32_t id) {
  // Fast O(1) path: callers register one module at a time with deduplicated edges.
  if (!vec.empty() && vec.back() == id) return;
  vec.push_back(id);
}

void eraseAllId(std::vector<uint32_t>& vec, uint32_t id) {
  vec.erase(std::remove(vec.begin(), vec.end(), id), vec.end());
}

std::string normalizePath(std::string_view p) {
  if (p.empty()) return {};
  // Fast ASCII path normalization avoiding heavy std::filesystem::path heap churn.
  if (p.find("//") == std::string_view::npos && p.find("./") == std::string_view::npos &&
      p.find("..") == std::string_view::npos) {
    return std::string(p);
  }
  auto norm = std::filesystem::path(p).lexically_normal().string();
  while (norm.size() > 2 && norm[0] == '.' && norm[1] == '/') {
    norm.erase(0, 2);
  }
  return norm;
}

// Binary serialization helpers for compact `.meta` ObjectCache sidecars.
constexpr char kMetaMagic[8] = {'L', 'V', 'M', 'E', 'T', 'A', '0', '1'};
constexpr uint32_t kMetaVersion = 1;

class BinWriter {
 public:
  void writeBytes(const void* p, size_t n) {
    buf_.append(static_cast<const char*>(p), n);
  }
  void writeU8(uint8_t v) { buf_.push_back(static_cast<char>(v)); }
  void writeU32(uint32_t v) { writeBytes(&v, sizeof(v)); }
  void writeU64(uint64_t v) { writeBytes(&v, sizeof(v)); }
  void writeStr(std::string_view s) {
    writeU32(static_cast<uint32_t>(s.size()));
    if (!s.empty()) writeBytes(s.data(), s.size());
  }
  void writeStrVec(const std::vector<std::string>& v) {
    writeU32(static_cast<uint32_t>(v.size()));
    for (const auto& s : v) writeStr(s);
  }
  std::string take() { return std::move(buf_); }

 private:
  std::string buf_;
};

class BinReader {
 public:
  explicit BinReader(std::string_view data) : data_(data) {}

  bool readBytes(void* dst, size_t n) {
    if (pos_ + n > data_.size()) return false;
    std::memcpy(dst, data_.data() + pos_, n);
    pos_ += n;
    return true;
  }
  bool readU8(uint8_t& out) { return readBytes(&out, 1); }
  bool readU32(uint32_t& out) { return readBytes(&out, sizeof(out)); }
  bool readU64(uint64_t& out) { return readBytes(&out, sizeof(out)); }
  bool readStr(std::string& out) {
    uint32_t len = 0;
    if (!readU32(len)) return false;
    if (pos_ + len > data_.size()) return false;
    out.assign(data_.data() + pos_, len);
    pos_ += len;
    return true;
  }
  bool readStrVec(std::vector<std::string>& out) {
    uint32_t count = 0;
    if (!readU32(count)) return false;
    if (count > 10'000'000) return false;
    out.clear();
    out.reserve(std::min<uint32_t>(count, 4096));
    for (uint32_t i = 0; i < count; ++i) {
      std::string s;
      if (!readStr(s)) return false;
      out.push_back(std::move(s));
    }
    return true;
  }
  bool atEnd() const { return pos_ == data_.size(); }

 private:
  std::string_view data_;
  size_t pos_ = 0;
};

json::Value symbolToJsonValue(const SymbolMetadata& sym) {
  json::Value obj = json::Value::object();
  obj["mangled_name"] = sym.mangled_name;
  obj["demangled_name"] =
      sym.demangled_name.empty() ? demangleSymbol(sym.mangled_name) : sym.demangled_name;
  obj["module_id"] = sym.module_id;
  obj["kind"] = symbolKindToStr(sym.kind);
  obj["linkage"] = linkageKindToStr(sym.linkage);
  obj["generation"] = sym.generation;
  if (sym.trampoline_slot != kInvalidSlotId) {
    obj["trampoline_slot"] = sym.trampoline_slot;
  } else {
    obj["trampoline_slot"] = nullptr;
  }
  obj["canonical_addr"] = json::formatHexPtr(sym.canonical_addr);
  obj["current_impl_addr"] = json::formatHexPtr(sym.current_impl_addr);
  obj["current_tier"] = tierToStr(sym.current_tier);
  obj["size_bytes"] = sym.size_bytes;
  obj["alignment"] = sym.alignment;
  obj["is_constant"] = sym.is_constant;
  obj["is_tls"] = sym.is_tls;
  obj["is_static_guard"] = sym.is_static_guard;
  obj["is_address_taken_local"] = sym.is_address_taken_local;
  obj["type_fingerprint"] = sym.type_fingerprint;
  obj["source_file"] = sym.source_file;
  obj["source_line"] = sym.source_line;
  if (sym.fn_sig.has_value()) {
    json::Value sig = json::Value::object();
    sig["calling_conv"] = sym.fn_sig->calling_conv;
    sig["is_vararg"] = sym.fn_sig->is_vararg;
    sig["return_type_fp"] = sym.fn_sig->return_type_fp;
    json::Value params = json::Value::array();
    for (const auto& p : sym.fn_sig->param_fps) params.asArrayMut().emplace_back(p);
    sig["param_fps"] = std::move(params);
    obj["fn_sig"] = std::move(sig);
  }
  if (!sym.vtable_slots.empty()) {
    json::Value slots = json::Value::array();
    for (const auto& s : sym.vtable_slots) slots.asArrayMut().emplace_back(s);
    obj["vtable_slots"] = std::move(slots);
  }
  return obj;
}

json::Value typeToJsonValue(const TypeSchema& ts) {
  json::Value obj = json::Value::object();
  obj["type_name"] = ts.type_name;
  obj["size_bytes"] = ts.size_bytes;
  obj["alignment"] = ts.alignment;
  obj["from_dwarf"] = ts.from_dwarf;
  obj["layout_hash"] = ts.layout_hash;
  json::Value fields = json::Value::array();
  for (const auto& f : ts.fields) {
    json::Value fo = json::Value::object();
    fo["name"] = f.name;
    fo["offset_bits"] = f.offset_bits;
    fo["size_bits"] = f.size_bits;
    fo["type_fingerprint"] = f.type_fingerprint;
    fields.asArrayMut().push_back(std::move(fo));
  }
  obj["fields"] = std::move(fields);
  return obj;
}

json::Value moduleSummaryToJsonValue(const ModuleProvenance& mod) {
  json::Value obj = json::Value::object();
  obj["module_id"] = mod.module_id;
  obj["source_file"] = mod.source_file;
  obj["producer"] = mod.producer;
  obj["bitcode_sha256"] = mod.bitcode_sha256;
  obj["compile_command"] = mod.compile_command;
  obj["generation"] = mod.generation;
  obj["defined_symbol_count"] = static_cast<uint64_t>(mod.defined_symbols.size());
  obj["referenced_symbol_count"] = static_cast<uint64_t>(mod.referenced_symbols.size());
  obj["included_header_count"] = static_cast<uint64_t>(mod.included_headers.size());
  obj["inlined_site_count"] = static_cast<uint64_t>(mod.inlined_sites.size());
  return obj;
}

}  // namespace

std::string MetadataStore::computeTypeLayoutHash(const TypeSchema& schema) {
  Sha256 h;
  h.feedStr("TypeSchemaV1:");
  h.feedU64(schema.size_bytes);
  h.feedU64(schema.alignment);
  h.feedU64(schema.fields.size());
  for (const auto& f : schema.fields) {
    h.feedU64(f.offset_bits);
    h.feedU64(f.size_bits);
    h.feedStr("|");
    if (schema.from_dwarf) {
      h.feedStr(f.name);
      h.feedStr(":");
    }
    h.feedStr(f.type_fingerprint);
    h.feedStr(";");
  }
  return h.finalHex();
}

uint32_t MetadataStore::internModuleIdLocked(std::string_view module_id,
                                             std::string_view source_file) {
  auto it = mod_id_to_intern_.find(module_id);
  uint32_t id = 0;
  if (it != mod_id_to_intern_.end()) {
    id = it->second;
  } else {
    id = static_cast<uint32_t>(interned_mod_ids_.size());
    interned_mod_ids_.emplace_back(module_id);
    interned_source_files_.emplace_back();
    interned_norm_sources_.emplace_back();
    module_symbols_.emplace_back();
    mod_id_to_intern_.emplace(interned_mod_ids_.back(), id);

    std::string_view base = basenameView(stripSubmoduleSuffix(module_id));
    if (!base.empty()) {
      auto& bucket = mod_basename_to_intern_[std::string(base)];
      appendUniqueId(bucket, id);
    }
  }

  if (!source_file.empty() && interned_source_files_[id] != source_file) {
    interned_source_files_[id].assign(source_file);
    std::string norm = normalizePath(source_file);
    interned_norm_sources_[id] = norm;
    if (!norm.empty()) {
      appendUniqueId(source_norm_to_intern_[norm], id);
      std::string_view sbase = basenameView(norm);
      if (!sbase.empty()) {
        appendUniqueId(source_basename_to_intern_[std::string(sbase)], id);
      }
    }
  }
  return id;
}

void MetadataStore::registerModule(const ModuleMetadataExtract& extract) {
  std::lock_guard<std::mutex> lock(mu_);
  registerModuleLocked(extract);
}

void MetadataStore::registerLazyModule(const std::string& module_id,
                                       std::string source_file,
                                       LazyModuleLoader loader) {
  if (module_id.empty() || !loader) return;
  std::lock_guard<std::mutex> lock(mu_);
  if (modules_.contains(module_id)) return;
  internModuleIdLocked(module_id, source_file);
  lazy_loaders_[module_id] = std::move(loader);
}

void MetadataStore::setHydrator(HydratorFn fn) {
  std::lock_guard<std::mutex> lock(hydrator_mu_);
  hydrator_ = std::move(fn);
}

void MetadataStore::setDeferredCounts(size_t extra_modules, size_t extra_symbols) {
  deferred_modules_.store(extra_modules, std::memory_order_release);
  deferred_symbols_.store(extra_symbols, std::memory_order_release);
}

void MetadataStore::addDeferredCounts(int64_t delta_modules, int64_t delta_symbols) {
  auto adjust = [](std::atomic<size_t>& counter, int64_t delta) {
    if (delta == 0) return;
    size_t cur = counter.load(std::memory_order_acquire);
    while (true) {
      size_t next = (delta < 0 && static_cast<size_t>(-delta) >= cur)
                        ? 0
                        : static_cast<size_t>(static_cast<int64_t>(cur) + delta);
      if (counter.compare_exchange_weak(cur, next, std::memory_order_acq_rel,
                                        std::memory_order_acquire)) {
        break;
      }
    }
  };
  adjust(deferred_modules_, delta_modules);
  adjust(deferred_symbols_, delta_symbols);
}

void MetadataStore::hydrate(std::string_view module_or_source) const {
  if (deferred_modules_.load(std::memory_order_acquire) == 0 &&
      deferred_symbols_.load(std::memory_order_acquire) == 0) {
    return;
  }
  HydratorFn fn;
  {
    std::lock_guard<std::mutex> lock(hydrator_mu_);
    fn = hydrator_;
  }
  if (fn) {
    fn(module_or_source);
  }
}

void MetadataStore::ensureModuleHydrated(std::string_view module_id) const {
  if (!module_id.empty()) {
    bool already_present = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      already_present = modules_.contains(module_id);
    }
    if (!already_present) {
      hydrate(module_id);
    }
  }
  LazyModuleLoader loader;
  std::string key;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = lazy_loaders_.find(module_id);
    if (it == lazy_loaders_.end()) return;
    key = it->first;
    loader = it->second;
  }
  auto loaded = loader ? loader() : std::nullopt;
  std::lock_guard<std::mutex> lock(mu_);
  auto it = lazy_loaders_.find(key);
  if (it == lazy_loaders_.end()) return;  // Another thread hydrated it concurrently.
  lazy_loaders_.erase(it);
  if (loaded.has_value()) {
    const_cast<MetadataStore*>(this)->registerModuleLocked(*loaded);
  }
}

void MetadataStore::hydrateAllLocked() const {
  if (lazy_loaders_.empty()) return;
  std::vector<std::pair<std::string, LazyModuleLoader>> pending;
  pending.reserve(lazy_loaders_.size());
  for (auto& [k, fn] : lazy_loaders_) pending.emplace_back(k, std::move(fn));
  lazy_loaders_.clear();
  for (auto& [k, fn] : pending) {
    (void)k;
    if (auto loaded = fn ? fn() : std::nullopt) {
      const_cast<MetadataStore*>(this)->registerModuleLocked(*loaded);
    }
  }
}

void MetadataStore::registerModuleLocked(const ModuleMetadataExtract& extract) {
  const std::string& mod_id = extract.provenance.module_id;
  if (mod_id.empty()) return;

  if (auto lit = lazy_loaders_.find(mod_id); lit != lazy_loaders_.end()) {
    lazy_loaders_.erase(lit);
  }

  const uint32_t intern_id = internModuleIdLocked(mod_id, extract.provenance.source_file);

  // Clean up old reverse-dependency and reverse-inlining entries only if replacing an existing module.
  if (auto old_it = modules_.find(mod_id); old_it != modules_.end()) {
    for (const auto& ref : old_it->second.referenced_symbols) {
      if (auto dit = rev_deps_.find(ref); dit != rev_deps_.end()) {
        eraseAllId(dit->second, intern_id);
        if (dit->second.empty()) rev_deps_.erase(dit);
      }
    }
    for (const auto& [callee, _] : old_it->second.inlined_sites) {
      if (auto iit = inlined_by_.find(callee); iit != inlined_by_.end()) {
        eraseAllId(iit->second, intern_id);
        if (iit->second.empty()) inlined_by_.erase(iit);
      }
    }
    module_symbols_[intern_id].clear();
  }

  ModuleProvenance prov = extract.provenance;
  if (prov.generation == 0) prov.generation = 1;
  auto [mod_it, inserted] = modules_.insert_or_assign(mod_id, std::move(prov));
  (void)inserted;
  const ModuleProvenance& stored_prov = mod_it->second;

  // O(1) amortized append using compact 4-byte dense module intern IDs (no O(N^2) string shifts!).
  for (const auto& ref : stored_prov.referenced_symbols) {
    if (!ref.empty()) {
      auto it = rev_deps_.find(ref);
      if (it == rev_deps_.end()) {
        rev_deps_.emplace(ref, std::vector<uint32_t>{intern_id});
      } else {
        appendUniqueId(it->second, intern_id);
      }
    }
  }
  for (const auto& [callee, _] : stored_prov.inlined_sites) {
    if (!callee.empty()) {
      auto it = inlined_by_.find(callee);
      if (it == inlined_by_.end()) {
        inlined_by_.emplace(callee, std::vector<uint32_t>{intern_id});
      } else {
        appendUniqueId(it->second, intern_id);
      }
    }
  }

  auto& mod_sym_list = module_symbols_[intern_id];
  mod_sym_list.reserve(extract.symbols.size());

  for (SymbolMetadata sym : extract.symbols) {
    if (sym.mangled_name.empty()) continue;
    if (sym.module_id.empty()) sym.module_id = mod_id;
    // Keep demangling lazy if caller did not populate demangled_name (avoids hundreds of
    // thousands of abi::__cxa_demangle calls during large VM startup).
    if (sym.kind == SymbolKind::Unknown) {
      if (sym.mangled_name.starts_with("_ZTV")) {
        sym.kind = SymbolKind::VTable;
      } else if (sym.mangled_name.starts_with("_ZTI") || sym.mangled_name.starts_with("_ZTS")) {
        sym.kind = SymbolKind::TypeInfo;
      }
    }
    sym.is_static_guard = isStaticLocalGuard(sym.mangled_name, sym.is_static_guard);
    if (sym.generation == 0) sym.generation = stored_prov.generation;

    auto existing = symbols_.find(sym.mangled_name);
    if (existing != symbols_.end()) {
      // Preserve live runtime bindings if the extract itself did not populate them.
      if (sym.trampoline_slot == kInvalidSlotId) {
        sym.trampoline_slot = existing->second.trampoline_slot;
      }
      if (sym.canonical_addr == nullptr) {
        sym.canonical_addr = existing->second.canonical_addr;
      }
      if (sym.current_impl_addr == nullptr) {
        sym.current_impl_addr = existing->second.current_impl_addr;
        sym.current_tier = existing->second.current_tier;
      }
      if (sym.demangled_name.empty() && !existing->second.demangled_name.empty()) {
        sym.demangled_name = existing->second.demangled_name;
      }
      // If another module already owns a weak/linkonce symbol and this isn't an upgrade
      // of the owning module, keep the existing live owner unless generation advanced.
      if (existing->second.module_id != mod_id &&
          existing->second.canonical_addr != nullptr &&
          sym.generation <= existing->second.generation &&
          (sym.linkage == LinkageKind::LinkOnceODR || sym.linkage == LinkageKind::WeakODR ||
           sym.linkage == LinkageKind::Weak)) {
        continue;
      }
    }
    mod_sym_list.push_back(sym.mangled_name);
    // Drop transient candidate constant bytes once registered (only used during swap matching).
    sym.const_init_bytes.reset();
    symbols_.insert_or_assign(sym.mangled_name, std::move(sym));
  }

  // Pre-scan non-DWARF TypeSchemas so any `<base>.<digits>` sibling (or duplicate `<base>`
  // within the same module, e.g. from existing cached `.meta` sidecars on disk) marks
  // `<base>` ambiguous before we register or later compare it.
  std::unordered_set<std::string_view> seen_bare_types_in_mod;
  for (const auto& ts : extract.types) {
    if (ts.from_dwarf || ts.type_name.empty()) continue;
    auto [base, has_num] = splitNumericSuffix(ts.type_name);
    if (base.empty()) continue;
    if (has_num) {
      ambiguous_types_.emplace(base.data(), base.size());
    } else if (!seen_bare_types_in_mod.insert(base).second) {
      ambiguous_types_.emplace(base.data(), base.size());
    }
  }

  for (TypeSchema ts : extract.types) {
    if (ts.type_name.empty()) continue;
    if (isEphemeralOrTemplateCollisionType(ts.type_name, ts.from_dwarf)) continue;
    if (ambiguous_types_.contains(ts.type_name)) continue;
    if (ts.layout_hash.empty()) {
      ts.layout_hash = computeTypeLayoutHash(ts);
    }
    auto it = types_.find(ts.type_name);
    if (it == types_.end()) {
      type_owner_module_.emplace(ts.type_name, intern_id);
      types_.emplace(ts.type_name, std::move(ts));
    } else {
      // If two distinct gen-1 modules already loaded in the same process disagree on the
      // layout of a bare non-mangled type name (e.g. Clang `-gsimple-template-names`
      // template instantiation collisions), record it as ambiguous so hotswap validation
      // never false-rejects unrelated template specializations.
      auto owner_it = type_owner_module_.find(ts.type_name);
      const bool different_gen1_module =
          (stored_prov.generation <= 1) && (owner_it != type_owner_module_.end()) &&
          (owner_it->second != intern_id);
      if (different_gen1_module && !ts.type_name.starts_with("_ZTS")) {
        const bool size_conflict = (it->second.size_bytes != ts.size_bytes);
        const bool align_conflict =
            (it->second.alignment != 0 && ts.alignment != 0 &&
             it->second.alignment != ts.alignment);
        const bool hash_conflict =
            (it->second.from_dwarf == ts.from_dwarf && !it->second.layout_hash.empty() &&
             !ts.layout_hash.empty() && it->second.layout_hash != ts.layout_hash);
        if (size_conflict || align_conflict || hash_conflict) {
          ambiguous_types_.insert(ts.type_name);
          continue;
        }
      }

      if (ts.from_dwarf && !it->second.from_dwarf) {
        it->second = std::move(ts);
      } else if (ts.from_dwarf == it->second.from_dwarf &&
                 ts.fields.size() > it->second.fields.size()) {
        it->second = std::move(ts);
      }
    }
  }
}

void MetadataStore::updateSymbolBinding(std::string_view mangled_name,
                                        SlotId trampoline_slot,
                                        void* canonical_addr,
                                        void* current_impl_addr,
                                        Tier tier,
                                        GenerationId generation) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = symbols_.find(mangled_name);
  if (it == symbols_.end()) {
    SymbolMetadata sym;
    sym.mangled_name.assign(mangled_name);
    sym.kind = (trampoline_slot != kInvalidSlotId) ? SymbolKind::Function : SymbolKind::Unknown;
    sym.trampoline_slot = trampoline_slot;
    sym.canonical_addr = canonical_addr;
    sym.current_impl_addr = current_impl_addr;
    sym.current_tier = tier;
    sym.generation = generation > 0 ? generation : 1;
    sym.is_static_guard = isStaticLocalGuard(mangled_name, false);
    symbols_.emplace(sym.mangled_name, std::move(sym));
    return;
  }
  if (trampoline_slot != kInvalidSlotId) it->second.trampoline_slot = trampoline_slot;
  if (canonical_addr != nullptr) it->second.canonical_addr = canonical_addr;
  if (current_impl_addr != nullptr) it->second.current_impl_addr = current_impl_addr;
  it->second.current_tier = tier;
  if (generation > 0) it->second.generation = generation;
}

bool MetadataStore::hasModule(std::string_view module_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  return modules_.contains(module_id) || lazy_loaders_.contains(module_id);
}

std::optional<GenerationId> MetadataStore::getModuleGeneration(std::string_view module_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  if (auto it = modules_.find(module_id); it != modules_.end()) {
    return it->second.generation;
  }
  if (lazy_loaders_.contains(module_id)) {
    return GenerationId{1};
  }
  return std::nullopt;
}

std::optional<SymbolMetadata> MetadataStore::getSymbol(std::string_view mangled_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = symbols_.find(mangled_name);
  if (it == symbols_.end()) return std::nullopt;
  return it->second;
}

std::optional<ModuleProvenance> MetadataStore::getModule(std::string_view module_id) const {
  ensureModuleHydrated(module_id);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = modules_.find(module_id);
  if (it == modules_.end()) return std::nullopt;
  return it->second;
}

std::optional<TypeSchema> MetadataStore::getType(std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = types_.find(type_name);
  if (it == types_.end()) return std::nullopt;
  return it->second;
}

std::vector<ModuleProvenance> MetadataStore::listModules() const {
  hydrate("");
  std::lock_guard<std::mutex> lock(mu_);
  hydrateAllLocked();
  std::vector<ModuleProvenance> out;
  out.reserve(modules_.size());
  for (const auto& [_, mod] : modules_) out.push_back(mod);
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.module_id < b.module_id; });
  return out;
}

std::vector<SymbolMetadata> MetadataStore::listModuleSymbols(std::string_view module_id) const {
  ensureModuleHydrated(module_id);
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<SymbolMetadata> out;
  auto iit = mod_id_to_intern_.find(module_id);
  if (iit == mod_id_to_intern_.end()) return out;
  const auto& sym_names = module_symbols_[iit->second];
  out.reserve(sym_names.size());
  for (const auto& name : sym_names) {
    if (auto sit = symbols_.find(name); sit != symbols_.end() && sit->second.module_id == module_id) {
      out.push_back(sit->second);
    }
  }
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.mangled_name < b.mangled_name; });
  return out;
}

std::vector<SymbolMetadata> MetadataStore::listAllSymbols() const {
  hydrate("");
  std::lock_guard<std::mutex> lock(mu_);
  hydrateAllLocked();
  std::vector<SymbolMetadata> out;
  out.reserve(symbols_.size());
  for (const auto& [_, sym] : symbols_) out.push_back(sym);
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.mangled_name < b.mangled_name; });
  return out;
}

std::optional<std::string> MetadataStore::resolveModuleId(
    std::string_view hint_module_id,
    std::string_view source_file,
    const std::vector<SymbolMetadata>& candidate_symbols) const {
  std::lock_guard<std::mutex> lock(mu_);

  if (!hint_module_id.empty()) {
    if (modules_.contains(hint_module_id) || lazy_loaders_.contains(hint_module_id)) {
      return std::string(hint_module_id);
    }
    // O(bucket) basename-indexed suffix match (e.g. "foo.o" -> "obj/dir/foo.o#0").
    std::string_view hint_base = basenameView(stripSubmoduleSuffix(hint_module_id));
    if (auto bit = mod_basename_to_intern_.find(hint_base); bit != mod_basename_to_intern_.end()) {
      std::vector<uint32_t> matches;
      for (uint32_t intern_id : bit->second) {
        const std::string& id = interned_mod_ids_[intern_id];
        std::string_view id_no_sub = stripSubmoduleSuffix(id);
        if (id == hint_module_id || id_no_sub == hint_module_id ||
            (id.size() > hint_module_id.size() && id.ends_with(hint_module_id) &&
             id[id.size() - hint_module_id.size() - 1] == '/') ||
            (id_no_sub.size() > hint_module_id.size() && id_no_sub.ends_with(hint_module_id) &&
             id_no_sub[id_no_sub.size() - hint_module_id.size() - 1] == '/')) {
          matches.push_back(intern_id);
        }
      }
      if (matches.size() == 1) return interned_mod_ids_[matches.front()];
    }
  }

  // O(bucket) match by normalized source_file path or basename.
  if (!source_file.empty()) {
    std::string norm_src = normalizePath(source_file);
    if (auto sit = source_norm_to_intern_.find(norm_src);
        sit != source_norm_to_intern_.end() && sit->second.size() == 1) {
      return interned_mod_ids_[sit->second.front()];
    }
    std::string_view base_src = basenameView(norm_src);
    if (auto bit = source_basename_to_intern_.find(base_src);
        bit != source_basename_to_intern_.end()) {
      std::vector<uint32_t> suffix_matches;
      for (uint32_t intern_id : bit->second) {
        const std::string& norm_mod = interned_norm_sources_[intern_id];
        if (norm_mod == norm_src) {
          suffix_matches.clear();
          suffix_matches.push_back(intern_id);
          break;
        }
        if (!norm_src.empty() && !norm_mod.empty() &&
            ((norm_mod.size() > norm_src.size() && norm_mod.ends_with(norm_src) &&
              norm_mod[norm_mod.size() - norm_src.size() - 1] == '/') ||
             (norm_src.size() > norm_mod.size() && norm_src.ends_with(norm_mod) &&
              norm_src[norm_src.size() - norm_mod.size() - 1] == '/'))) {
          suffix_matches.push_back(intern_id);
        }
      }
      if (suffix_matches.size() == 1) return interned_mod_ids_[suffix_matches.front()];
    }
  }

  // Match by maximum overlapping defined symbols (preferring strong External definitions so
  // shared inline/template linkonce_odr symbols never falsely match an unrelated TU).
  if (!candidate_symbols.empty()) {
    std::unordered_map<std::string_view, size_t> strong_overlap;
    std::unordered_map<std::string_view, size_t> weak_overlap;
    for (const auto& cand_sym : candidate_symbols) {
      auto it = symbols_.find(cand_sym.mangled_name);
      if (it != symbols_.end() && !it->second.module_id.empty()) {
        if (cand_sym.linkage == LinkageKind::External &&
            it->second.linkage == LinkageKind::External) {
          strong_overlap[it->second.module_id] += 1;
        } else {
          weak_overlap[it->second.module_id] += 1;
        }
      }
    }
    std::string_view best_mod;
    size_t best_score = 0;
    for (const auto& [mod, score] : strong_overlap) {
      if (score > best_score) {
        best_score = score;
        best_mod = mod;
      }
    }
    if (!best_mod.empty()) return std::string(best_mod);
    for (const auto& [mod, score] : weak_overlap) {
      if (score > best_score && score * 2 >= candidate_symbols.size()) {
        best_score = score;
        best_mod = mod;
      }
    }
    if (!best_mod.empty()) return std::string(best_mod);
  }

  return std::nullopt;
}

void MetadataStore::setModuleGeneration(std::string_view module_id, GenerationId generation) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = modules_.find(module_id);
  if (it != modules_.end()) {
    it->second.generation = generation;
  }
}

void MetadataStore::collectInlinersForKeyLocked(std::string_view key,
                                                uint32_t exclude_intern,
                                                std::vector<uint32_t>& out_ids) const {
  if (key.empty()) return;
  auto it = inlined_by_.find(key);
  if (it == inlined_by_.end()) return;
  for (uint32_t id : it->second) {
    if (id != exclude_intern) out_ids.push_back(id);
  }
}

std::vector<std::string> MetadataStore::findDependentModules(std::string_view symbol_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<uint32_t> ids;
  if (auto it = rev_deps_.find(symbol_name); it != rev_deps_.end()) {
    ids.insert(ids.end(), it->second.begin(), it->second.end());
  }
  collectInlinersForKeyLocked(symbol_name, UINT32_MAX, ids);
  if (!symbol_name.empty()) {
    std::string demangled = demangleSymbol(symbol_name);
    if (demangled != symbol_name) {
      collectInlinersForKeyLocked(demangled, UINT32_MAX, ids);
    }
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  std::vector<std::string> out;
  out.reserve(ids.size());
  for (uint32_t id : ids) out.push_back(interned_mod_ids_[id]);
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<std::string> MetadataStore::findModulesInlining(std::string_view symbol_or_loc) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<uint32_t> ids;
  if (symbol_or_loc.empty()) return {};
  collectInlinersForKeyLocked(symbol_or_loc, UINT32_MAX, ids);
  std::string demangled = demangleSymbol(symbol_or_loc);
  if (demangled != symbol_or_loc) {
    collectInlinersForKeyLocked(demangled, UINT32_MAX, ids);
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  std::vector<std::string> out;
  out.reserve(ids.size());
  for (uint32_t id : ids) out.push_back(interned_mod_ids_[id]);
  std::sort(out.begin(), out.end());
  return out;
}

std::vector<CompatibilityDiff> MetadataStore::validateSwapCandidate(
    const std::string& module_id,
    const ModuleMetadataExtract& candidate) const {
  ensureModuleHydrated(module_id);
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<CompatibilityDiff> diffs;

  // Pre-index __llvmvm_migrate_<sym> hooks once (O(S) instead of O(G * S)).
  std::unordered_set<std::string_view> migration_hooks;
  constexpr std::string_view kMigPrefix = "__llvmvm_migrate_";
  for (const auto& s : candidate.symbols) {
    if (s.kind == SymbolKind::Function && s.mangled_name.starts_with(kMigPrefix)) {
      migration_hooks.insert(std::string_view(s.mangled_name).substr(kMigPrefix.size()));
    }
  }

  // 1. Validate TypeSchema struct/class layouts against live TypeSchemaRegistry.
  std::unordered_set<std::string_view> cand_seen_bare_types;
  std::unordered_set<std::string_view> cand_collided_types;
  for (const auto& t : candidate.types) {
    if (t.from_dwarf || t.type_name.empty()) continue;
    auto [base, has_num] = splitNumericSuffix(t.type_name);
    if (base.empty()) continue;
    if (has_num) {
      cand_collided_types.insert(base);
    } else if (!cand_seen_bare_types.insert(base).second) {
      cand_collided_types.insert(base);
    }
  }

  const bool module_already_loaded = modules_.contains(module_id);
  const bool simple_template_names_detected = ambiguous_types_.size() >= 3;
  for (const auto& cand_type : candidate.types) {
    if (cand_type.type_name.empty()) continue;
    if (isEphemeralOrTemplateCollisionType(cand_type.type_name, cand_type.from_dwarf)) {
      continue;
    }
    if (!cand_type.from_dwarf && cand_collided_types.contains(cand_type.type_name)) {
      continue;
    }
    if (ambiguous_types_.contains(cand_type.type_name)) {
      continue;
    }
    if (!cand_type.from_dwarf && !module_already_loaded && simple_template_names_detected &&
        !cand_type.type_name.starts_with("_ZTS")) {
      continue;
    }
    auto live_it = types_.find(cand_type.type_name);
    if (live_it == types_.end()) continue;
    const TypeSchema& live = live_it->second;

    if (live.size_bytes != cand_type.size_bytes) {
      std::ostringstream oss;
      oss << "struct/class '" << cand_type.type_name << "' size changed from "
          << live.size_bytes << " bytes to " << cand_type.size_bytes << " bytes";
      diffs.push_back({CompatibilityDiff::Severity::Breaking, "struct_layout",
                       cand_type.type_name, oss.str()});
      continue;
    }
    if (live.alignment != 0 && cand_type.alignment != 0 &&
        live.alignment != cand_type.alignment) {
      std::ostringstream oss;
      oss << "struct/class '" << cand_type.type_name << "' alignment changed from "
          << live.alignment << " to " << cand_type.alignment << " bytes";
      diffs.push_back({CompatibilityDiff::Severity::Breaking, "struct_layout",
                       cand_type.type_name, oss.str()});
      continue;
    }

    // Compare field-by-field when both schemas originate from the same metadata granularity
    // (both DWARF or both LLVM StructType), or compare field offsets/sizes when both populated.
    if (!live.fields.empty() && !cand_type.fields.empty()) {
      const bool same_source = (live.from_dwarf == cand_type.from_dwarf);
      if (same_source) {
        if (live.fields.size() != cand_type.fields.size()) {
          std::ostringstream oss;
          oss << "struct/class '" << cand_type.type_name << "' field count changed from "
              << live.fields.size() << " to " << cand_type.fields.size();
          diffs.push_back({CompatibilityDiff::Severity::Breaking, "struct_layout",
                           cand_type.type_name, oss.str()});
          continue;
        }
        bool field_mismatch = false;
        for (size_t i = 0; i < live.fields.size(); ++i) {
          const auto& lf = live.fields[i];
          const auto& cf = cand_type.fields[i];
          if (lf.offset_bits != cf.offset_bits || lf.size_bits != cf.size_bits ||
              lf.type_fingerprint != cf.type_fingerprint ||
              (live.from_dwarf && lf.name != cf.name)) {
            std::ostringstream oss;
            oss << "struct/class '" << cand_type.type_name << "' field[" << i << "] mismatch: "
                << "old(" << lf.name << " @" << lf.offset_bits << "b, " << lf.size_bits
                << "b, " << lf.type_fingerprint << ") vs new(" << cf.name << " @"
                << cf.offset_bits << "b, " << cf.size_bits << "b, " << cf.type_fingerprint << ")";
            diffs.push_back({CompatibilityDiff::Severity::Breaking, "struct_layout",
                             cand_type.type_name, oss.str()});
            field_mismatch = true;
            break;
          }
        }
        if (field_mismatch) continue;
      }

      const std::string live_hash =
          live.layout_hash.empty() ? computeTypeLayoutHash(live) : live.layout_hash;
      const std::string cand_hash =
          cand_type.layout_hash.empty() ? computeTypeLayoutHash(cand_type) : cand_type.layout_hash;
      if (same_source && live_hash != cand_hash) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "struct_layout",
                         cand_type.type_name,
                         "layout hash mismatch (" + live_hash.substr(0, 12) + " -> " +
                             cand_hash.substr(0, 12) + ")"});
      }
    }
  }

  // Track candidate symbol names for removed-symbol detection.
  std::unordered_set<std::string> cand_sym_names;
  cand_sym_names.reserve(candidate.symbols.size());

  // 2. Validate symbols: function signatures, mutable globals, static locals, vtables, RTTI.
  for (const auto& cand : candidate.symbols) {
    if (cand.mangled_name.empty()) continue;
    cand_sym_names.insert(cand.mangled_name);

    auto live_it = symbols_.find(cand.mangled_name);
    if (live_it == symbols_.end()) continue;
    const SymbolMetadata& live = live_it->second;

    const bool cand_vtable = isVTableSymbol(cand.mangled_name, cand.kind);
    const bool live_vtable = isVTableSymbol(live.mangled_name, live.kind);
    const bool cand_rtti = isTypeInfoSymbol(cand.mangled_name, cand.kind);
    const bool live_rtti = isTypeInfoSymbol(live.mangled_name, live.kind);

    // Kind compatibility check (allow GlobalConst <-> GlobalVar if explicitly handled below).
    if (live.kind != SymbolKind::Unknown && cand.kind != SymbolKind::Unknown &&
        live.kind != cand.kind) {
      const bool both_global_data =
          (live.kind == SymbolKind::GlobalVar || live.kind == SymbolKind::GlobalConst) &&
          (cand.kind == SymbolKind::GlobalVar || cand.kind == SymbolKind::GlobalConst);
      if (!both_global_data && !(live_vtable && cand_vtable) && !(live_rtti && cand_rtti)) {
        std::ostringstream oss;
        oss << "symbol '" << cand.mangled_name << "' changed kind from "
            << symbolKindToStr(live.kind) << " to " << symbolKindToStr(cand.kind);
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "fn_signature",
                         cand.mangled_name, oss.str()});
        continue;
      }
    }

    // 2a. Function signature compatibility.
    if (cand.kind == SymbolKind::Function && live.fn_sig.has_value() && cand.fn_sig.has_value()) {
      const auto& ls = *live.fn_sig;
      const auto& cs = *cand.fn_sig;
      if (ls.calling_conv != cs.calling_conv) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "fn_signature",
                         cand.mangled_name,
                         "calling convention changed (" + std::to_string(ls.calling_conv) +
                             " -> " + std::to_string(cs.calling_conv) + ")"});
      } else if (ls.is_vararg != cs.is_vararg) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "fn_signature",
                         cand.mangled_name,
                         std::string("vararg qualification changed (") +
                             (ls.is_vararg ? "vararg" : "fixed") + " -> " +
                             (cs.is_vararg ? "vararg" : "fixed") + ")"});
      } else if (ls.return_type_fp != cs.return_type_fp) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "fn_signature",
                         cand.mangled_name,
                         "return type changed (" + ls.return_type_fp + " -> " +
                             cs.return_type_fp + ")"});
      } else if (ls.param_fps != cs.param_fps) {
        std::ostringstream oss;
        oss << "parameter signature changed (count " << ls.param_fps.size() << " -> "
            << cs.param_fps.size() << ")";
        size_t n = std::min(ls.param_fps.size(), cs.param_fps.size());
        for (size_t i = 0; i < n; ++i) {
          if (ls.param_fps[i] != cs.param_fps[i]) {
            oss << "; arg " << i << ": " << ls.param_fps[i] << " -> " << cs.param_fps[i];
            break;
          }
        }
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "fn_signature",
                         cand.mangled_name, oss.str()});
      }
      continue;
    }

    // 2b. VTable (_ZTV*) compatibility: slot count, ordering, and derived override detection.
    if (cand_vtable || live_vtable) {
      if (live.size_bytes > 0 && cand.size_bytes > 0 && live.size_bytes != cand.size_bytes) {
        std::ostringstream oss;
        oss << "vtable '" << cand.mangled_name << "' size changed from "
            << live.size_bytes << " to " << cand.size_bytes << " bytes";
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "vtable",
                         cand.mangled_name, oss.str()});
        continue;
      }
      if (!live.vtable_slots.empty() && !cand.vtable_slots.empty()) {
        if (live.vtable_slots.size() != cand.vtable_slots.size()) {
          std::ostringstream oss;
          oss << "vtable '" << cand.mangled_name << "' slot count changed from "
              << live.vtable_slots.size() << " to " << cand.vtable_slots.size();
          diffs.push_back({CompatibilityDiff::Severity::Breaking, "vtable",
                           cand.mangled_name, oss.str()});
          continue;
        }
        // Build index of live function slot positions to detect slot reordering.
        std::unordered_map<std::string, size_t> live_fn_pos;
        for (size_t i = 0; i < live.vtable_slots.size(); ++i) {
          if (!isNonFunctionVtableSlot(live.vtable_slots[i]) &&
              !isPureVirtualSlot(live.vtable_slots[i])) {
            live_fn_pos.emplace(live.vtable_slots[i], i);
          }
        }
        for (size_t i = 0; i < live.vtable_slots.size(); ++i) {
          const auto& ls = live.vtable_slots[i];
          const auto& cs = cand.vtable_slots[i];
          if (ls == cs) continue;

          if (isNonFunctionVtableSlot(ls) || isNonFunctionVtableSlot(cs)) {
            std::ostringstream oss;
            oss << "vtable '" << cand.mangled_name << "' non-method metadata slot[" << i
                << "] changed ('" << ls << "' -> '" << cs << "')";
            diffs.push_back({CompatibilityDiff::Severity::Breaking, "vtable",
                             cand.mangled_name, oss.str()});
            break;
          }
          // Check if the candidate function previously lived at a different slot (reordering!).
          if (auto pit = live_fn_pos.find(cs); pit != live_fn_pos.end() && pit->second != i) {
            std::ostringstream oss;
            oss << "vtable '" << cand.mangled_name << "' virtual methods reordered: '"
                << cs << "' moved from slot " << pit->second << " to slot " << i;
            diffs.push_back({CompatibilityDiff::Severity::Breaking, "vtable",
                             cand.mangled_name, oss.str()});
            break;
          }
          // Compatible in-place virtual override change (e.g. Base::f -> Derived::f).
          std::ostringstream oss;
          oss << "vtable '" << cand.mangled_name << "' slot[" << i << "] override updated ('"
              << ls << "' -> '" << cs << "'); will patch slot atomically";
          diffs.push_back({CompatibilityDiff::Severity::Info, "vtable",
                           cand.mangled_name, oss.str()});
        }
      }
      continue;
    }

    // 2c. RTTI (_ZTI* / _ZTS*) compatibility.
    if (cand_rtti || live_rtti) {
      if (live.size_bytes > 0 && cand.size_bytes > 0 && live.size_bytes != cand.size_bytes) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "vtable",
                         cand.mangled_name,
                         "RTTI object '" + cand.mangled_name + "' size changed (" +
                             std::to_string(live.size_bytes) + " -> " +
                             std::to_string(cand.size_bytes) + ")"});
      }
      continue;
    }

    // 2d. Mutable globals, static locals (_ZZ*), guards (_ZGVZ*), and TLS globals.
    const bool is_mutable_global =
        (!cand.is_constant && cand.kind != SymbolKind::GlobalConst) ||
        (!live.is_constant && live.kind != SymbolKind::GlobalConst) ||
        isStaticLocalGuard(cand.mangled_name, cand.is_static_guard) ||
        isStaticLocalVar(cand.mangled_name);

    if (is_mutable_global && cand.kind != SymbolKind::Function) {
      const bool has_mig = migration_hooks.contains(cand.mangled_name);
      if (live.is_tls != cand.is_tls) {
        diffs.push_back({CompatibilityDiff::Severity::Breaking, "global_layout",
                         cand.mangled_name,
                         "global '" + cand.mangled_name + "' changed TLS storage class"});
        continue;
      }
      if (live.size_bytes > 0 && cand.size_bytes > 0 && live.size_bytes != cand.size_bytes) {
        std::ostringstream oss;
        oss << "mutable global '" << cand.mangled_name << "' size changed from "
            << live.size_bytes << " to " << cand.size_bytes << " bytes";
        if (has_mig) {
          oss << " (migration hook __llvmvm_migrate_" << cand.mangled_name << " present)";
          diffs.push_back({CompatibilityDiff::Severity::Info, "global_layout",
                           cand.mangled_name, oss.str()});
        } else {
          oss << "; define __llvmvm_migrate_" << cand.mangled_name
              << " or pass --allow-state-reset";
          diffs.push_back({CompatibilityDiff::Severity::Breaking, "global_layout",
                           cand.mangled_name, oss.str()});
        }
        continue;
      }
      if (live.alignment > 0 && cand.alignment > live.alignment) {
        std::ostringstream oss;
        oss << "mutable global '" << cand.mangled_name << "' alignment increased from "
            << live.alignment << " to " << cand.alignment << " bytes";
        if (has_mig) {
          oss << " (migration hook present)";
          diffs.push_back({CompatibilityDiff::Severity::Info, "global_layout",
                           cand.mangled_name, oss.str()});
        } else {
          diffs.push_back({CompatibilityDiff::Severity::Breaking, "global_layout",
                           cand.mangled_name, oss.str()});
        }
        continue;
      }
      if (!live.type_fingerprint.empty() && !cand.type_fingerprint.empty() &&
          live.type_fingerprint != cand.type_fingerprint) {
        std::ostringstream oss;
        oss << "mutable global '" << cand.mangled_name << "' type changed ("
            << live.type_fingerprint << " -> " << cand.type_fingerprint << ")";
        if (has_mig) {
          oss << " (migration hook present)";
          diffs.push_back({CompatibilityDiff::Severity::Info, "global_layout",
                           cand.mangled_name, oss.str()});
        } else {
          diffs.push_back({CompatibilityDiff::Severity::Breaking, "global_layout",
                           cand.mangled_name, oss.str()});
        }
      }
    }
  }

  const uint32_t self_intern = [&]() -> uint32_t {
    auto it = mod_id_to_intern_.find(module_id);
    return it == mod_id_to_intern_.end() ? UINT32_MAX : it->second;
  }();

  // 3. Warn if any previously exported strong symbol from `module_id` was removed while depended on.
  //    (Skip LinkOnceODR/WeakODR/Internal helpers since -O0 vs -O2 naturally emits different COMDAT sets.)
  if (auto old_mod = modules_.find(module_id); old_mod != modules_.end()) {
    for (const auto& old_sym : old_mod->second.defined_symbols) {
      if (cand_sym_names.contains(old_sym)) continue;
      if (auto sit = symbols_.find(old_sym); sit != symbols_.end()) {
        if (sit->second.linkage != LinkageKind::External &&
            sit->second.linkage != LinkageKind::Common) {
          continue;
        }
      }
      if (auto dep_it = rev_deps_.find(old_sym); dep_it != rev_deps_.end()) {
        size_t ext_count = 0;
        std::string_view first_user;
        for (uint32_t uid : dep_it->second) {
          if (uid != self_intern) {
            if (first_user.empty()) first_user = interned_mod_ids_[uid];
            ++ext_count;
          }
        }
        if (ext_count > 0) {
          diffs.push_back({CompatibilityDiff::Severity::Warning, "removed_symbol",
                           old_sym,
                           "symbol removed in candidate while referenced by " +
                               std::to_string(ext_count) + " other module(s) (e.g. " +
                               std::string(first_user) + ")"});
        }
      }
    }
  }

  // 4. O(F) exact hash check for cross-module inlining of modified functions (emits at most
  //    one aggregated warning per symbol instead of scanning all inlined_by_ entries).
  std::vector<uint32_t> inliner_ids;
  for (const auto& cand : candidate.symbols) {
    if (cand.kind != SymbolKind::Function) continue;
    if (cand.linkage == LinkageKind::Internal || cand.linkage == LinkageKind::Private) continue;
    inliner_ids.clear();
    collectInlinersForKeyLocked(cand.mangled_name, self_intern, inliner_ids);
    if (!cand.demangled_name.empty() && cand.demangled_name != cand.mangled_name) {
      collectInlinersForKeyLocked(cand.demangled_name, self_intern, inliner_ids);
      std::string_view short_name = extractShortCppName(cand.demangled_name);
      if (short_name != cand.demangled_name && short_name != cand.mangled_name &&
          cand.linkage == LinkageKind::External) {
        collectInlinersForKeyLocked(short_name, self_intern, inliner_ids);
      }
    }
    if (inliner_ids.empty()) continue;
    std::sort(inliner_ids.begin(), inliner_ids.end());
    inliner_ids.erase(std::unique(inliner_ids.begin(), inliner_ids.end()), inliner_ids.end());
    if (inliner_ids.size() <= 4) {
      for (uint32_t uid : inliner_ids) {
        diffs.push_back({CompatibilityDiff::Severity::Warning, "inlined_callee",
                         cand.mangled_name,
                         "function '" + cand.mangled_name + "' was inlined into module '" +
                             interned_mod_ids_[uid] + "'; swap together for full effect"});
      }
    } else {
      diffs.push_back({CompatibilityDiff::Severity::Warning, "inlined_callee",
                       cand.mangled_name,
                       "function '" + cand.mangled_name + "' was inlined into " +
                           std::to_string(inliner_ids.size()) + " other modules (e.g. '" +
                           interned_mod_ids_[inliner_ids[0]] + "', '" +
                           interned_mod_ids_[inliner_ids[1]] + "')"});
    }
  }

  return diffs;
}

std::unordered_map<std::string, void*> MetadataStore::collectPreservedGlobals(
    const std::string& module_id,
    const ModuleMetadataExtract& candidate,
    bool allow_state_reset) const {
  ensureModuleHydrated(module_id);
  std::lock_guard<std::mutex> lock(mu_);
  std::unordered_map<std::string, void*> preserved;

  std::unordered_set<std::string_view> migration_hooks;
  constexpr std::string_view kMigPrefix = "__llvmvm_migrate_";
  for (const auto& s : candidate.symbols) {
    if (s.kind == SymbolKind::Function && s.mangled_name.starts_with(kMigPrefix)) {
      migration_hooks.insert(std::string_view(s.mangled_name).substr(kMigPrefix.size()));
    }
  }

  for (const auto& cand : candidate.symbols) {
    if (cand.mangled_name.empty()) continue;
    if (cand.kind == SymbolKind::Function) continue;

    auto it = symbols_.find(cand.mangled_name);
    if (it == symbols_.end() || it->second.canonical_addr == nullptr) continue;
    const SymbolMetadata& live = it->second;

    const bool is_vtable = isVTableSymbol(cand.mangled_name, cand.kind) ||
                           isVTableSymbol(live.mangled_name, live.kind);
    const bool is_rtti = isTypeInfoSymbol(cand.mangled_name, cand.kind) ||
                         isTypeInfoSymbol(live.mangled_name, live.kind);

    // Always preserve VTables (_ZTV*) and RTTI (_ZTI* / _ZTS*) at their original address
    // so existing heap object vptrs and dynamic_cast/catch identity never break!
    if (is_vtable || is_rtti) {
      preserved.emplace(cand.mangled_name, live.canonical_addr);
      continue;
    }

    // Read-only constants (string literals .str*, jump tables, constant pools) MUST normally
    // be versioned fresh so edited constants take effect immediately. However, for non-local,
    // non-unnamed_addr, pointer-free RO constants whose live bytes match the candidate bytes
    // identically (e.g. pointer-identity keys such as Supplement::kSupplementName), preserve
    // `live.canonical_addr` so cross-TU pointer equality stays intact across hotswaps.
    if (cand.is_constant || cand.kind == SymbolKind::GlobalConst) {
      if (cand.const_init_bytes.has_value() && !cand.const_init_bytes->empty() &&
          live.size_bytes > 0 && cand.size_bytes == live.size_bytes &&
          cand.const_init_bytes->size() == live.size_bytes &&
          (cand.alignment == 0 || live.alignment == 0 || cand.alignment <= live.alignment) &&
          std::memcmp(live.canonical_addr, cand.const_init_bytes->data(),
                      cand.const_init_bytes->size()) == 0) {
        preserved.emplace(cand.mangled_name, live.canonical_addr);
      }
      continue;
    }

    // TLS variables are handled by EmulatedTLS per-thread storage.
    if (cand.is_tls || live.is_tls) {
      continue;
    }

    // If a migration hook exists, do NOT preserve the old address so new storage is allocated
    // and __llvmvm_migrate_<sym>(old_ptr, new_ptr) copies/migrates the state!
    if (migration_hooks.contains(cand.mangled_name)) {
      continue;
    }

    const bool size_compat =
        (live.size_bytes == 0 || cand.size_bytes == 0 || live.size_bytes == cand.size_bytes);
    const bool align_compat =
        (live.alignment == 0 || cand.alignment == 0 || cand.alignment <= live.alignment);
    const bool type_compat =
        (live.type_fingerprint.empty() || cand.type_fingerprint.empty() ||
         live.type_fingerprint == cand.type_fingerprint);

    if (size_compat && align_compat && type_compat) {
      // Preserve live mutable global / _ZZ* static local / _ZGVZ* guard in place!
      preserved.emplace(cand.mangled_name, live.canonical_addr);
    } else if (!allow_state_reset) {
      // Validation would normally reject incompatible globals when !allow_state_reset,
      // but if force_breaking is used without state reset we still avoid binding wrong size.
      continue;
    }
  }

  return preserved;
}

Result<std::string> MetadataStore::serializeExtract(const ModuleMetadataExtract& extract) {
  BinWriter w;
  w.writeBytes(kMetaMagic, sizeof(kMetaMagic));
  w.writeU32(kMetaVersion);

  // Provenance
  const auto& p = extract.provenance;
  w.writeStr(p.module_id);
  w.writeStr(p.source_file);
  w.writeStrVec(p.included_headers);
  w.writeStr(p.producer);
  w.writeStr(p.bitcode_sha256);
  w.writeStr(p.compile_command);
  w.writeU32(p.generation);
  w.writeStrVec(p.defined_symbols);
  w.writeStrVec(p.referenced_symbols);
  w.writeU32(static_cast<uint32_t>(p.inlined_sites.size()));
  for (const auto& [callee, callers] : p.inlined_sites) {
    w.writeStr(callee);
    w.writeStrVec(callers);
  }

  // Symbols
  w.writeU32(static_cast<uint32_t>(extract.symbols.size()));
  for (const auto& s : extract.symbols) {
    w.writeStr(s.mangled_name);
    w.writeStr(s.demangled_name);
    w.writeStr(s.module_id);
    w.writeU8(static_cast<uint8_t>(s.kind));
    w.writeU8(static_cast<uint8_t>(s.linkage));
    w.writeU32(s.generation);
    w.writeU8(static_cast<uint8_t>(s.current_tier));
    w.writeU64(s.size_bytes);
    w.writeU32(s.alignment);
    uint8_t flags = 0;
    if (s.is_constant) flags |= 1u << 0;
    if (s.is_tls) flags |= 1u << 1;
    if (s.is_static_guard) flags |= 1u << 2;
    if (s.is_address_taken_local) flags |= 1u << 3;
    if (s.fn_sig.has_value()) flags |= 1u << 4;
    w.writeU8(flags);
    w.writeStr(s.type_fingerprint);
    if (s.fn_sig.has_value()) {
      w.writeU32(s.fn_sig->calling_conv);
      w.writeU8(s.fn_sig->is_vararg ? 1 : 0);
      w.writeStr(s.fn_sig->return_type_fp);
      w.writeStrVec(s.fn_sig->param_fps);
    }
    w.writeStrVec(s.vtable_slots);
    w.writeStr(s.source_file);
    w.writeU32(s.source_line);
  }

  // TypeSchemas
  w.writeU32(static_cast<uint32_t>(extract.types.size()));
  for (const auto& t : extract.types) {
    w.writeStr(t.type_name);
    w.writeU64(t.size_bytes);
    w.writeU32(t.alignment);
    w.writeU8(t.from_dwarf ? 1 : 0);
    w.writeStr(t.layout_hash);
    w.writeU32(static_cast<uint32_t>(t.fields.size()));
    for (const auto& f : t.fields) {
      w.writeStr(f.name);
      w.writeU64(f.offset_bits);
      w.writeU64(f.size_bits);
      w.writeStr(f.type_fingerprint);
    }
  }

  // Trampoline bindings
  w.writeU32(static_cast<uint32_t>(extract.trampoline_bindings.size()));
  for (const auto& [canon, body] : extract.trampoline_bindings) {
    w.writeStr(canon);
    w.writeStr(body);
  }

  // Constructors
  w.writeU32(static_cast<uint32_t>(extract.ctors.size()));
  for (const auto& [prio, fn] : extract.ctors) {
    w.writeU32(prio);
    w.writeStr(fn);
  }

  return w.take();
}

Result<ModuleMetadataExtract> MetadataStore::deserializeExtract(std::string_view data) {
  BinReader r(data);
  char magic[8] = {};
  uint32_t ver = 0;
  if (!r.readBytes(magic, sizeof(magic)) || std::memcmp(magic, kMetaMagic, 8) != 0) {
    return Error::make(ErrorCode::ParseError, "invalid .meta sidecar magic");
  }
  if (!r.readU32(ver) || ver != kMetaVersion) {
    return Error::make(ErrorCode::ParseError, "unsupported .meta sidecar version");
  }

  ModuleMetadataExtract ext;
  auto& p = ext.provenance;
  if (!r.readStr(p.module_id) || !r.readStr(p.source_file) ||
      !r.readStrVec(p.included_headers) || !r.readStr(p.producer) ||
      !r.readStr(p.bitcode_sha256) || !r.readStr(p.compile_command) ||
      !r.readU32(p.generation) || !r.readStrVec(p.defined_symbols) ||
      !r.readStrVec(p.referenced_symbols)) {
    return Error::make(ErrorCode::ParseError, "truncated .meta provenance");
  }

  uint32_t inline_count = 0;
  if (!r.readU32(inline_count) || inline_count > 10'000'000) {
    return Error::make(ErrorCode::ParseError, "invalid .meta inlined_sites count");
  }
  for (uint32_t i = 0; i < inline_count; ++i) {
    std::string callee;
    std::vector<std::string> callers;
    if (!r.readStr(callee) || !r.readStrVec(callers)) {
      return Error::make(ErrorCode::ParseError, "truncated .meta inlined_sites");
    }
    p.inlined_sites.emplace(std::move(callee), std::move(callers));
  }

  uint32_t sym_count = 0;
  if (!r.readU32(sym_count) || sym_count > 10'000'000) {
    return Error::make(ErrorCode::ParseError, "invalid .meta symbol count");
  }
  ext.symbols.reserve(std::min<uint32_t>(sym_count, 4096));
  for (uint32_t i = 0; i < sym_count; ++i) {
    SymbolMetadata s;
    uint8_t kind = 0, linkage = 0, tier = 0, flags = 0;
    if (!r.readStr(s.mangled_name) || !r.readStr(s.demangled_name) ||
        !r.readStr(s.module_id) || !r.readU8(kind) || !r.readU8(linkage) ||
        !r.readU32(s.generation) || !r.readU8(tier) || !r.readU64(s.size_bytes) ||
        !r.readU32(s.alignment) || !r.readU8(flags) || !r.readStr(s.type_fingerprint)) {
      return Error::make(ErrorCode::ParseError, "truncated .meta symbol");
    }
    s.kind = static_cast<SymbolKind>(kind);
    s.linkage = static_cast<LinkageKind>(linkage);
    s.current_tier = static_cast<Tier>(tier);
    s.is_constant = (flags & (1u << 0)) != 0;
    s.is_tls = (flags & (1u << 1)) != 0;
    s.is_static_guard = (flags & (1u << 2)) != 0;
    s.is_address_taken_local = (flags & (1u << 3)) != 0;
    if (flags & (1u << 4)) {
      FunctionSignature sig;
      uint8_t vararg = 0;
      if (!r.readU32(sig.calling_conv) || !r.readU8(vararg) ||
          !r.readStr(sig.return_type_fp) || !r.readStrVec(sig.param_fps)) {
        return Error::make(ErrorCode::ParseError, "truncated .meta fn_sig");
      }
      sig.is_vararg = vararg != 0;
      s.fn_sig = std::move(sig);
    }
    if (!r.readStrVec(s.vtable_slots) || !r.readStr(s.source_file) || !r.readU32(s.source_line)) {
      return Error::make(ErrorCode::ParseError, "truncated .meta symbol tail");
    }
    ext.symbols.push_back(std::move(s));
  }

  uint32_t type_count = 0;
  if (!r.readU32(type_count) || type_count > 10'000'000) {
    return Error::make(ErrorCode::ParseError, "invalid .meta type count");
  }
  ext.types.reserve(std::min<uint32_t>(type_count, 4096));
  for (uint32_t i = 0; i < type_count; ++i) {
    TypeSchema t;
    uint8_t from_dwarf = 0;
    uint32_t field_count = 0;
    if (!r.readStr(t.type_name) || !r.readU64(t.size_bytes) || !r.readU32(t.alignment) ||
        !r.readU8(from_dwarf) || !r.readStr(t.layout_hash) || !r.readU32(field_count) ||
        field_count > 1'000'000) {
      return Error::make(ErrorCode::ParseError, "truncated .meta type");
    }
    t.from_dwarf = from_dwarf != 0;
    t.fields.reserve(std::min<uint32_t>(field_count, 256));
    for (uint32_t j = 0; j < field_count; ++j) {
      StructFieldSchema f;
      if (!r.readStr(f.name) || !r.readU64(f.offset_bits) || !r.readU64(f.size_bits) ||
          !r.readStr(f.type_fingerprint)) {
        return Error::make(ErrorCode::ParseError, "truncated .meta type field");
      }
      t.fields.push_back(std::move(f));
    }
    ext.types.push_back(std::move(t));
  }

  uint32_t bind_count = 0;
  if (!r.readU32(bind_count) || bind_count > 10'000'000) {
    return Error::make(ErrorCode::ParseError, "invalid .meta trampoline_bindings count");
  }
  ext.trampoline_bindings.reserve(std::min<uint32_t>(bind_count, 4096));
  for (uint32_t i = 0; i < bind_count; ++i) {
    std::string a, b;
    if (!r.readStr(a) || !r.readStr(b)) {
      return Error::make(ErrorCode::ParseError, "truncated .meta trampoline_bindings");
    }
    ext.trampoline_bindings.emplace_back(std::move(a), std::move(b));
  }

  uint32_t ctor_count = 0;
  if (!r.readU32(ctor_count) || ctor_count > 1'000'000) {
    return Error::make(ErrorCode::ParseError, "invalid .meta ctor count");
  }
  ext.ctors.reserve(std::min<uint32_t>(ctor_count, 256));
  for (uint32_t i = 0; i < ctor_count; ++i) {
    uint32_t prio = 0;
    std::string fn;
    if (!r.readU32(prio) || !r.readStr(fn)) {
      return Error::make(ErrorCode::ParseError, "truncated .meta ctors");
    }
    ext.ctors.emplace_back(prio, std::move(fn));
  }

  if (!r.atEnd()) {
    return Error::make(ErrorCode::ParseError, "trailing bytes in .meta sidecar");
  }
  return ext;
}

std::string MetadataStore::toJsonModules() const {
  hydrate("");
  std::lock_guard<std::mutex> lock(mu_);
  // Stream directly to JSON without deep-copying ModuleProvenance symbol/inlined vectors!
  struct EntryRef {
    std::string_view id;
    const ModuleProvenance* prov;
    uint32_t intern_id;
  };
  std::vector<EntryRef> entries;
  entries.reserve(modules_.size() + lazy_loaders_.size());
  for (const auto& [id, prov] : modules_) {
    entries.push_back({id, &prov, UINT32_MAX});
  }
  for (const auto& [id, _] : lazy_loaders_) {
    auto iit = mod_id_to_intern_.find(id);
    entries.push_back({id, nullptr, iit == mod_id_to_intern_.end() ? UINT32_MAX : iit->second});
  }
  std::sort(entries.begin(), entries.end(),
            [](const EntryRef& a, const EntryRef& b) { return a.id < b.id; });

  std::string out;
  out.reserve(entries.size() * 256 + 16);
  out.push_back('[');
  for (size_t i = 0; i < entries.size(); ++i) {
    if (i > 0) out.push_back(',');
    out.append("{\"module_id\":");
    json::appendEscapedString(out, entries[i].id);
    if (const auto* m = entries[i].prov) {
      out.append(",\"source_file\":");
      json::appendEscapedString(out, m->source_file);
      out.append(",\"producer\":");
      json::appendEscapedString(out, m->producer);
      out.append(",\"bitcode_sha256\":");
      json::appendEscapedString(out, m->bitcode_sha256);
      out.append(",\"compile_command\":");
      json::appendEscapedString(out, m->compile_command);
      out.append(",\"generation\":");
      out.append(std::to_string(m->generation));
      out.append(",\"defined_symbol_count\":");
      out.append(std::to_string(m->defined_symbols.size()));
      out.append(",\"referenced_symbol_count\":");
      out.append(std::to_string(m->referenced_symbols.size()));
      out.append(",\"included_header_count\":");
      out.append(std::to_string(m->included_headers.size()));
      out.append(",\"inlined_site_count\":");
      out.append(std::to_string(m->inlined_sites.size()));
    } else {
      std::string_view src =
          (entries[i].intern_id != UINT32_MAX) ? interned_source_files_[entries[i].intern_id] : "";
      out.append(",\"source_file\":");
      json::appendEscapedString(out, src);
      out.append(",\"generation\":1,\"lazy\":true");
    }
    out.push_back('}');
  }
  out.push_back(']');
  return out;
}

std::string MetadataStore::toJsonSymbol(std::string_view mangled_name) const {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (auto it = symbols_.find(mangled_name); it != symbols_.end()) {
      json::Value obj = symbolToJsonValue(it->second);
      obj["found"] = true;
      return json::dump(obj);
    }
  }
  hydrate(mangled_name);
  std::lock_guard<std::mutex> lock(mu_);
  auto it = symbols_.find(mangled_name);
  if (it == symbols_.end()) {
    // Fallback: match by demangled name if caller passed a human-readable C++ name.
    for (const auto& [_, sym] : symbols_) {
      if (sym.demangled_name == mangled_name) {
        json::Value obj = symbolToJsonValue(sym);
        obj["found"] = true;
        return json::dump(obj);
      }
    }
    json::Value obj = json::Value::object();
    obj["found"] = false;
    obj["query"] = std::string(mangled_name);
    return json::dump(obj);
  }
  json::Value obj = symbolToJsonValue(it->second);
  obj["found"] = true;
  return json::dump(obj);
}

std::string MetadataStore::toJsonModuleDetail(std::string_view module_id) const {
  ensureModuleHydrated(module_id);
  std::string resolved;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (modules_.contains(module_id) || lazy_loaders_.contains(module_id)) {
      resolved.assign(module_id);
    } else {
      std::string_view base = basenameView(stripSubmoduleSuffix(module_id));
      if (auto bit = mod_basename_to_intern_.find(base); bit != mod_basename_to_intern_.end()) {
        for (uint32_t iid : bit->second) {
          if (interned_mod_ids_[iid].ends_with(module_id)) {
            resolved = interned_mod_ids_[iid];
            break;
          }
        }
      }
    }
  }
  if (!resolved.empty()) ensureModuleHydrated(resolved);

  std::lock_guard<std::mutex> lock(mu_);
  auto it = resolved.empty() ? modules_.end() : modules_.find(resolved);
  if (it == modules_.end()) {
    json::Value obj = json::Value::object();
    obj["found"] = false;
    obj["query"] = std::string(module_id);
    return json::dump(obj);
  }
  const auto& mod = it->second;
  json::Value obj = moduleSummaryToJsonValue(mod);
  obj["found"] = true;

  json::Value headers = json::Value::array();
  for (const auto& h : mod.included_headers) headers.asArrayMut().emplace_back(h);
  obj["included_headers"] = std::move(headers);

  json::Value defs = json::Value::array();
  for (const auto& s : mod.defined_symbols) defs.asArrayMut().emplace_back(s);
  obj["defined_symbols"] = std::move(defs);

  json::Value refs = json::Value::array();
  for (const auto& s : mod.referenced_symbols) refs.asArrayMut().emplace_back(s);
  obj["referenced_symbols"] = std::move(refs);

  json::Value inl = json::Value::object();
  for (const auto& [callee, callers] : mod.inlined_sites) {
    json::Value arr = json::Value::array();
    for (const auto& c : callers) arr.asArrayMut().emplace_back(c);
    inl[callee] = std::move(arr);
  }
  obj["inlined_sites"] = std::move(inl);

  json::Value syms = json::Value::array();
  if (auto iit = mod_id_to_intern_.find(mod.module_id); iit != mod_id_to_intern_.end()) {
    for (const auto& name : module_symbols_[iit->second]) {
      if (auto sit = symbols_.find(name);
          sit != symbols_.end() && sit->second.module_id == mod.module_id) {
        syms.asArrayMut().push_back(symbolToJsonValue(sit->second));
      }
    }
  }
  obj["symbols"] = std::move(syms);
  return json::dump(obj);
}

std::string MetadataStore::toJsonType(std::string_view type_name) const {
  hydrate("");
  std::lock_guard<std::mutex> lock(mu_);
  auto it = types_.find(type_name);
  if (it == types_.end()) {
    json::Value matches = json::Value::array();
    for (const auto& [name, ts] : types_) {
      if (type_name.empty() || name.find(type_name) != std::string::npos) {
        matches.asArrayMut().push_back(typeToJsonValue(ts));
      }
    }
    json::Value obj = json::Value::object();
    obj["found"] = !matches.asArray().empty();
    obj["query"] = std::string(type_name);
    obj["matches"] = std::move(matches);
    return json::dump(obj);
  }
  json::Value obj = typeToJsonValue(it->second);
  obj["found"] = true;
  return json::dump(obj);
}

std::string MetadataStore::toJsonDependencies(std::string_view symbol_name) const {
  hydrate("");
  auto deps = findDependentModules(symbol_name);
  auto inliners = findModulesInlining(symbol_name);
  auto sym = getSymbol(symbol_name);

  json::Value obj = json::Value::object();
  obj["symbol"] = std::string(symbol_name);
  if (sym.has_value()) {
    obj["defining_module"] = sym->module_id;
    obj["demangled_name"] =
        sym->demangled_name.empty() ? demangleSymbol(sym->mangled_name) : sym->demangled_name;
  }
  json::Value dep_arr = json::Value::array();
  for (const auto& d : deps) dep_arr.asArrayMut().emplace_back(d);
  obj["dependent_modules"] = std::move(dep_arr);

  json::Value inl_arr = json::Value::array();
  for (const auto& m : inliners) inl_arr.asArrayMut().emplace_back(m);
  obj["inlined_into_modules"] = std::move(inl_arr);
  return json::dump(obj);
}

size_t MetadataStore::moduleCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return modules_.size() + lazy_loaders_.size() +
         deferred_modules_.load(std::memory_order_acquire);
}

size_t MetadataStore::symbolCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return symbols_.size() + deferred_symbols_.load(std::memory_order_acquire);
}

}  // namespace llvmvm::hotswap
