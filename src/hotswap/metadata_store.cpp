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
  return kind == SymbolKind::TypeInfo || name.starts_with("_ZTI") || name.starts_with("_ZTS");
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
    if (auto dot = name.rfind('.'); dot != std::string_view::npos && dot + 1 < name.size()) {
      bool all_digits = true;
      for (size_t i = dot + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
          all_digits = false;
          break;
        }
      }
      if (all_digits) return true;
    }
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

bool hasMigrationHook(const ModuleMetadataExtract& candidate, std::string_view sym_name) {
  std::string hook = "__llvmvm_migrate_";
  hook.append(sym_name);
  for (const auto& s : candidate.symbols) {
    if (s.mangled_name == hook && s.kind == SymbolKind::Function) {
      return true;
    }
  }
  return false;
}

void insertSortedUnique(std::vector<std::string>& vec, const std::string& val) {
  auto it = std::lower_bound(vec.begin(), vec.end(), val);
  if (it == vec.end() || *it != val) {
    vec.insert(it, val);
  }
}

void eraseFromSorted(std::vector<std::string>& vec, const std::string& val) {
  auto it = std::lower_bound(vec.begin(), vec.end(), val);
  if (it != vec.end() && *it == val) {
    vec.erase(it);
  }
}

std::string normalizePath(std::string_view p) {
  if (p.empty()) return {};
  std::error_code ec;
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
  obj["demangled_name"] = sym.demangled_name;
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

void MetadataStore::registerModule(const ModuleMetadataExtract& extract) {
  std::lock_guard<std::mutex> lock(mu_);
  const std::string& mod_id = extract.provenance.module_id;
  if (mod_id.empty()) return;

  // Clean up old reverse-dependency and reverse-inlining entries if replacing an existing module.
  if (auto old_it = modules_.find(mod_id); old_it != modules_.end()) {
    for (const auto& ref : old_it->second.referenced_symbols) {
      if (auto dit = rev_deps_.find(ref); dit != rev_deps_.end()) {
        eraseFromSorted(dit->second, mod_id);
        if (dit->second.empty()) rev_deps_.erase(dit);
      }
    }
    for (const auto& [callee, _] : old_it->second.inlined_sites) {
      if (auto iit = inlined_by_.find(callee); iit != inlined_by_.end()) {
        eraseFromSorted(iit->second, mod_id);
        if (iit->second.empty()) inlined_by_.erase(iit);
      }
    }
  }

  ModuleProvenance prov = extract.provenance;
  if (prov.generation == 0) prov.generation = 1;
  modules_[mod_id] = prov;

  for (const auto& ref : prov.referenced_symbols) {
    if (!ref.empty()) {
      insertSortedUnique(rev_deps_[ref], mod_id);
    }
  }
  for (const auto& [callee, _] : prov.inlined_sites) {
    if (!callee.empty()) {
      insertSortedUnique(inlined_by_[callee], mod_id);
    }
  }

  for (SymbolMetadata sym : extract.symbols) {
    if (sym.mangled_name.empty()) continue;
    if (sym.module_id.empty()) sym.module_id = mod_id;
    if (sym.demangled_name.empty()) {
      sym.demangled_name = demangleSymbol(sym.mangled_name);
    }
    if (sym.kind == SymbolKind::Unknown) {
      if (sym.mangled_name.starts_with("_ZTV")) {
        sym.kind = SymbolKind::VTable;
      } else if (sym.mangled_name.starts_with("_ZTI") || sym.mangled_name.starts_with("_ZTS")) {
        sym.kind = SymbolKind::TypeInfo;
      }
    }
    sym.is_static_guard = isStaticLocalGuard(sym.mangled_name, sym.is_static_guard);
    if (sym.generation == 0) sym.generation = prov.generation;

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
    symbols_[sym.mangled_name] = std::move(sym);
  }

  for (TypeSchema ts : extract.types) {
    if (ts.type_name.empty()) continue;
    if (isEphemeralOrTemplateCollisionType(ts.type_name, ts.from_dwarf)) continue;
    if (ts.layout_hash.empty()) {
      ts.layout_hash = computeTypeLayoutHash(ts);
    }
    auto it = types_.find(ts.type_name);
    if (it == types_.end()) {
      type_owner_module_[ts.type_name] = mod_id;
      types_.emplace(ts.type_name, std::move(ts));
    } else {
      // If two distinct gen-1 modules already loaded in the same process disagree on the
      // size/alignment of a bare non-mangled type name (classic Clang `-gsimple-template-names`
      // template instantiation collision like `blink::Vector` 72B vs 272B or
      // `blink::StaticSingleton` 16B vs 32B), record it as ambiguous so hotswap validation
      // never false-rejects unrelated template specializations!
      auto owner_it = type_owner_module_.find(ts.type_name);
      const bool different_gen1_module =
          (prov.generation <= 1) && (owner_it != type_owner_module_.end()) &&
          (owner_it->second != mod_id);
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
        }
      }

      if (ts.from_dwarf && !it->second.from_dwarf) {
        // Upgrade anonymous StructType schema with richer DWARF field-level schema.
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
  std::string key(mangled_name);
  auto it = symbols_.find(key);
  if (it == symbols_.end()) {
    SymbolMetadata sym;
    sym.mangled_name = key;
    sym.demangled_name = demangleSymbol(mangled_name);
    sym.kind = (trampoline_slot != kInvalidSlotId) ? SymbolKind::Function : SymbolKind::Unknown;
    sym.trampoline_slot = trampoline_slot;
    sym.canonical_addr = canonical_addr;
    sym.current_impl_addr = current_impl_addr;
    sym.current_tier = tier;
    sym.generation = generation > 0 ? generation : 1;
    sym.is_static_guard = isStaticLocalGuard(mangled_name, false);
    symbols_.emplace(std::move(key), std::move(sym));
    return;
  }
  if (trampoline_slot != kInvalidSlotId) it->second.trampoline_slot = trampoline_slot;
  if (canonical_addr != nullptr) it->second.canonical_addr = canonical_addr;
  if (current_impl_addr != nullptr) it->second.current_impl_addr = current_impl_addr;
  it->second.current_tier = tier;
  if (generation > 0) it->second.generation = generation;
}

std::optional<SymbolMetadata> MetadataStore::getSymbol(std::string_view mangled_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = symbols_.find(std::string(mangled_name));
  if (it == symbols_.end()) return std::nullopt;
  return it->second;
}

std::optional<ModuleProvenance> MetadataStore::getModule(std::string_view module_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = modules_.find(std::string(module_id));
  if (it == modules_.end()) return std::nullopt;
  return it->second;
}

std::optional<TypeSchema> MetadataStore::getType(std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = types_.find(std::string(type_name));
  if (it == types_.end()) return std::nullopt;
  return it->second;
}

std::vector<ModuleProvenance> MetadataStore::listModules() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<ModuleProvenance> out;
  out.reserve(modules_.size());
  for (const auto& [_, mod] : modules_) out.push_back(mod);
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.module_id < b.module_id; });
  return out;
}

std::vector<SymbolMetadata> MetadataStore::listModuleSymbols(std::string_view module_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<SymbolMetadata> out;
  for (const auto& [_, sym] : symbols_) {
    if (sym.module_id == module_id) out.push_back(sym);
  }
  std::sort(out.begin(), out.end(),
            [](const auto& a, const auto& b) { return a.mangled_name < b.mangled_name; });
  return out;
}

std::vector<SymbolMetadata> MetadataStore::listAllSymbols() const {
  std::lock_guard<std::mutex> lock(mu_);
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
    std::string hint(hint_module_id);
    if (modules_.count(hint)) return hint;
    // Try suffix match (e.g. "foo.o" matching "obj/chrome/foo.o#0" or "/abs/foo.o#0").
    std::vector<std::string> matches;
    for (const auto& [id, _] : modules_) {
      std::string_view id_no_sub = id;
      if (auto hash = id_no_sub.rfind('#'); hash != std::string_view::npos) {
        id_no_sub = id_no_sub.substr(0, hash);
      }
      if (id == hint || id_no_sub == hint ||
          (id.size() > hint.size() && id.ends_with(hint) &&
           id[id.size() - hint.size() - 1] == '/') ||
          (id_no_sub.size() > hint.size() && id_no_sub.ends_with(hint) &&
           id_no_sub[id_no_sub.size() - hint.size() - 1] == '/')) {
        matches.push_back(id);
      }
    }
    if (matches.size() == 1) return matches.front();
  }

  // Match by normalized source_file path.
  if (!source_file.empty()) {
    std::string norm_src = normalizePath(source_file);
    std::string base_src = std::filesystem::path(norm_src).filename().string();
    std::vector<std::string> exact_matches;
    std::vector<std::string> suffix_matches;
    for (const auto& [id, prov] : modules_) {
      if (prov.source_file.empty()) continue;
      std::string norm_mod = normalizePath(prov.source_file);
      if (norm_mod == norm_src) {
        exact_matches.push_back(id);
      } else if (!norm_src.empty() && !norm_mod.empty() &&
                 ((norm_mod.size() > norm_src.size() && norm_mod.ends_with(norm_src) &&
                   norm_mod[norm_mod.size() - norm_src.size() - 1] == '/') ||
                  (norm_src.size() > norm_mod.size() && norm_src.ends_with(norm_mod) &&
                   norm_src[norm_src.size() - norm_mod.size() - 1] == '/'))) {
        suffix_matches.push_back(id);
      }
    }
    if (exact_matches.size() == 1) return exact_matches.front();
    if (exact_matches.empty() && suffix_matches.size() == 1) return suffix_matches.front();
    (void)base_src;
  }

  // Match by maximum overlapping defined symbols (preferring strong External definitions so
  // shared inline/template linkonce_odr symbols never falsely match an unrelated TU).
  if (!candidate_symbols.empty()) {
    std::unordered_map<std::string, size_t> strong_overlap;
    std::unordered_map<std::string, size_t> weak_overlap;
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
    std::string best_mod;
    size_t best_score = 0;
    for (const auto& [mod, score] : strong_overlap) {
      if (score > best_score) {
        best_score = score;
        best_mod = mod;
      }
    }
    if (!best_mod.empty()) return best_mod;
    // Only fall back to weak/ODR overlap when there are no strong matches AND overlap is substantial.
    for (const auto& [mod, score] : weak_overlap) {
      if (score > best_score && score * 2 >= candidate_symbols.size()) {
        best_score = score;
        best_mod = mod;
      }
    }
    if (!best_mod.empty()) return best_mod;
  }

  return std::nullopt;
}

void MetadataStore::setModuleGeneration(std::string_view module_id, GenerationId generation) {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = modules_.find(std::string(module_id));
  if (it != modules_.end()) {
    it->second.generation = generation;
  }
}

std::vector<std::string> MetadataStore::findDependentModules(std::string_view symbol_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  if (auto it = rev_deps_.find(std::string(symbol_name)); it != rev_deps_.end()) {
    out = it->second;
  }
  // Also include modules that inlined this symbol.
  std::string demangled = demangleSymbol(symbol_name);
  for (const auto& [callee, mods] : inlined_by_) {
    if (callee == symbol_name || callee == demangled ||
        (!symbol_name.empty() && callee.find(symbol_name) != std::string::npos)) {
      for (const auto& m : mods) insertSortedUnique(out, m);
    }
  }
  return out;
}

std::vector<std::string> MetadataStore::findModulesInlining(std::string_view symbol_or_loc) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::string> out;
  if (symbol_or_loc.empty()) return out;
  std::string demangled = demangleSymbol(symbol_or_loc);
  for (const auto& [callee, mods] : inlined_by_) {
    if (callee == symbol_or_loc || callee == demangled ||
        callee.find(symbol_or_loc) != std::string::npos ||
        (!demangled.empty() && demangled != symbol_or_loc &&
         callee.find(demangled) != std::string::npos)) {
      for (const auto& m : mods) insertSortedUnique(out, m);
    }
  }
  return out;
}

std::vector<CompatibilityDiff> MetadataStore::validateSwapCandidate(
    const std::string& module_id,
    const ModuleMetadataExtract& candidate) const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<CompatibilityDiff> diffs;

  // 1. Validate TypeSchema struct/class layouts against live TypeSchemaRegistry.
  const bool module_already_loaded = modules_.count(module_id) > 0;
  const bool simple_template_names_detected = ambiguous_types_.size() >= 3;
  for (const auto& cand_type : candidate.types) {
    if (cand_type.type_name.empty()) continue;
    if (isEphemeralOrTemplateCollisionType(cand_type.type_name, cand_type.from_dwarf)) {
      continue;
    }
    if (ambiguous_types_.count(cand_type.type_name)) {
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
      const bool has_mig = hasMigrationHook(candidate, cand.mangled_name);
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

  // 3. Warn if any previously exported symbol from `module_id` was removed while depended on.
  if (auto old_mod = modules_.find(module_id); old_mod != modules_.end()) {
    for (const auto& old_sym : old_mod->second.defined_symbols) {
      if (cand_sym_names.count(old_sym)) continue;
      if (auto dep_it = rev_deps_.find(old_sym); dep_it != rev_deps_.end()) {
        std::vector<std::string> ext_users;
        for (const auto& user_mod : dep_it->second) {
          if (user_mod != module_id) ext_users.push_back(user_mod);
        }
        if (!ext_users.empty()) {
          diffs.push_back({CompatibilityDiff::Severity::Warning, "removed_symbol",
                           old_sym,
                           "symbol removed in candidate while referenced by " +
                               std::to_string(ext_users.size()) + " other module(s) (e.g. " +
                               ext_users.front() + ")"});
        }
      }
    }
  }

  // 4. Warn if another loaded module inlined any function modified in this candidate.
  for (const auto& cand : candidate.symbols) {
    if (cand.kind != SymbolKind::Function) continue;
    const std::string demangled =
        cand.demangled_name.empty() ? demangleSymbol(cand.mangled_name) : cand.demangled_name;
    std::vector<std::string> inliners;
    for (const auto& [callee, mods] : inlined_by_) {
      if (callee == cand.mangled_name || callee == demangled ||
          callee.find(cand.mangled_name) != std::string::npos) {
        for (const auto& m : mods) {
          if (m != module_id) insertSortedUnique(inliners, m);
        }
      }
    }
    for (const auto& other_mod : inliners) {
      diffs.push_back({CompatibilityDiff::Severity::Warning, "inlined_callee",
                       cand.mangled_name,
                       "function '" + cand.mangled_name + "' was inlined into module '" +
                           other_mod + "'; swap together for full effect"});
    }
  }

  return diffs;
}

std::unordered_map<std::string, void*> MetadataStore::collectPreservedGlobals(
    const std::string& module_id,
    const ModuleMetadataExtract& candidate,
    bool allow_state_reset) const {
  (void)module_id;
  std::lock_guard<std::mutex> lock(mu_);
  std::unordered_map<std::string, void*> preserved;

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

    // Read-only constants (string literals .str*, jump tables, constant pools) MUST NOT be
    // preserved so HotswapRewritePass versions them fresh and new strings take effect immediately!
    if (cand.is_constant || cand.kind == SymbolKind::GlobalConst) {
      continue;
    }

    // TLS variables are handled by EmulatedTLS per-thread storage.
    if (cand.is_tls || live.is_tls) {
      continue;
    }

    // If a migration hook exists, do NOT preserve the old address so new storage is allocated
    // and __llvmvm_migrate_<sym>(old_ptr, new_ptr) copies/migrates the state!
    if (hasMigrationHook(candidate, cand.mangled_name)) {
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
  auto mods = listModules();
  json::Value arr = json::Value::array();
  for (const auto& m : mods) {
    arr.asArrayMut().push_back(moduleSummaryToJsonValue(m));
  }
  return json::dump(arr);
}

std::string MetadataStore::toJsonSymbol(std::string_view mangled_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = symbols_.find(std::string(mangled_name));
  if (it == symbols_.end()) {
    // Fallback: match by demangled name if caller passed a human-readable C++ name.
    for (const auto& [_, sym] : symbols_) {
      if (sym.demangled_name == mangled_name) {
        return json::dump(symbolToJsonValue(sym));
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
  std::lock_guard<std::mutex> lock(mu_);
  auto it = modules_.find(std::string(module_id));
  if (it == modules_.end()) {
    // Try suffix match for ergonomics.
    for (const auto& [id, _] : modules_) {
      if (id.ends_with(module_id)) {
        it = modules_.find(id);
        break;
      }
    }
  }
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
  for (const auto& [_, sym] : symbols_) {
    if (sym.module_id == mod.module_id) {
      syms.asArrayMut().push_back(symbolToJsonValue(sym));
    }
  }
  obj["symbols"] = std::move(syms);
  return json::dump(obj);
}

std::string MetadataStore::toJsonType(std::string_view type_name) const {
  std::lock_guard<std::mutex> lock(mu_);
  auto it = types_.find(std::string(type_name));
  if (it == types_.end()) {
    // Allow substring match when returning all matching types, or report not found.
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
  auto deps = findDependentModules(symbol_name);
  auto inliners = findModulesInlining(symbol_name);
  auto sym = getSymbol(symbol_name);

  json::Value obj = json::Value::object();
  obj["symbol"] = std::string(symbol_name);
  if (sym.has_value()) {
    obj["defining_module"] = sym->module_id;
    obj["demangled_name"] = sym->demangled_name;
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
  return modules_.size();
}

size_t MetadataStore::symbolCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return symbols_.size();
}

}  // namespace llvmvm::hotswap
