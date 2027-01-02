#include "llvmvm/index/indexer.h"
#include "llvmvm/index/manifest_format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/AsmParser/Parser.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/IRObjectFile.h>
#include <llvm/Object/IRSymtab.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Allocator.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/StringSaver.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/MC/StringTableBuilder.h>

#include "llvmvm/core/logging.h"
#include "llvmvm/core/util.h"

namespace llvmvm::index {

namespace {

namespace fs = std::filesystem;

void ensureLLVMTargetsInitialized() {
  static std::once_flag once;
  std::call_once(once, []() {
    llvm::InitializeAllTargetInfos();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
  });
}

inline uint64_t alignUp64(uint64_t v, uint64_t a) {
  return (v + a - 1) & ~(a - 1);
}

inline uint32_t nextPowerOfTwo32(uint64_t v) {
  if (v <= 16) return 16;
  uint64_t p = 16;
  while (p < v && p < (1ULL << 31)) p <<= 1;
  return static_cast<uint32_t>(p);
}

inline uint64_t manifestSymbolHash(std::string_view name) {
  uint64_t h = xxhash64(name);
  return h == 0 ? 1 : h;
}

bool isValidCIdentifier(std::string_view s) {
  if (s.empty()) return false;
  auto is_alpha_or_us = [](unsigned char c) { return std::isalpha(c) || c == '_'; };
  auto is_alnum_or_us = [](unsigned char c) { return std::isalnum(c) || c == '_'; };
  if (!is_alpha_or_us(static_cast<unsigned char>(s[0]))) return false;
  for (size_t i = 1; i < s.size(); ++i) {
    if (!is_alnum_or_us(static_cast<unsigned char>(s[i]))) return false;
  }
  return true;
}

bool isStandardSectionName(std::string_view sec) {
  if (sec.empty() || sec[0] == '.') return true;
  if (util::startsWith(sec, "__llvm_")) return false;
  return false;
}

std::optional<uint32_t> parseInitArrayPriority(std::string_view sec) {
  if (sec == ".init_array" || sec == ".ctors") return 65535u;
  if (util::startsWith(sec, ".init_array.")) {
    std::string_view suffix = sec.substr(12);
    if (suffix.empty()) return 65535u;
    uint32_t val = 0;
    for (char c : suffix) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return 65535u;
      val = val * 10u + static_cast<uint32_t>(c - '0');
    }
    return val;
  }
  if (util::startsWith(sec, ".ctors.")) {
    std::string_view suffix = sec.substr(7);
    if (suffix.empty()) return 65535u;
    uint32_t val = 0;
    for (char c : suffix) {
      if (!std::isdigit(static_cast<unsigned char>(c))) return 65535u;
      val = val * 10u + static_cast<uint32_t>(c - '0');
    }
    return val <= 65535u ? (65535u - val) : 0u;
  }
  return std::nullopt;
}

bool isDtorSection(std::string_view sec) {
  return sec == ".fini_array" || util::startsWith(sec, ".fini_array.") ||
         sec == ".dtors" || util::startsWith(sec, ".dtors.");
}

bool isSharedLibPath(std::string_view p) {
  std::string_view base = util::baseName(p);
  if (util::endsWith(base, ".so")) return true;
  size_t pos = base.find(".so.");
  return pos != std::string_view::npos && pos > 0;
}

bool isArchivePath(std::string_view p) {
  return util::endsWith(p, ".a") || util::endsWith(p, ".rlib");
}

bool isRustRlibPath(std::string_view p) {
  return util::endsWith(p, ".rlib");
}

bool isRmetaMemberName(std::string_view name) {
  std::string_view base = util::baseName(name);
  return base == "lib.rmeta" || util::endsWith(base, ".rmeta");
}

int linkageRank(LinkageKind l) {
  switch (l) {
    case LinkageKind::External:    return 3;
    case LinkageKind::Weak:
    case LinkageKind::WeakODR:
    case LinkageKind::LinkOnceODR: return 2;
    case LinkageKind::Common:      return 1;
    case LinkageKind::Internal:
    case LinkageKind::Private:     return 0;
  }
  return 0;
}

SymbolKind classifySymbolKind(std::string_view name,
                              bool is_exec,
                              bool is_tls,
                              bool is_indirect) {
  if (is_tls) return SymbolKind::TLS;
  if (is_indirect) return SymbolKind::Alias;
  if (is_exec) return SymbolKind::Function;
  if (util::startsWith(name, "_ZTV")) return SymbolKind::VTable;
  if (util::startsWith(name, "_ZTI") || util::startsWith(name, "_ZTS")) {
    return SymbolKind::TypeInfo;
  }
  return SymbolKind::GlobalVar;
}

// ============================================================================
// Ninja Parsing Helpers
// ============================================================================

std::string unescapeNinjaToken(std::string_view tok) {
  std::string out;
  out.reserve(tok.size());
  for (size_t i = 0; i < tok.size(); ++i) {
    if (tok[i] == '$' && i + 1 < tok.size()) {
      char next = tok[++i];
      if (next == '$' || next == ':' || next == ' ') {
        out.push_back(next);
      } else {
        out.push_back('$');
        out.push_back(next);
      }
    } else {
      out.push_back(tok[i]);
    }
  }
  return out;
}

// Splits a Ninja space-separated token list respecting `$ ` escaped spaces.
std::vector<std::string> splitNinjaTokens(std::string_view s) {
  std::vector<std::string> tokens;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    if (i >= s.size()) break;
    std::string tok;
    while (i < s.size()) {
      if (s[i] == '$' && i + 1 < s.size()) {
        char next = s[i + 1];
        if (next == ' ' || next == ':' || next == '$') {
          tok.push_back(next);
          i += 2;
          continue;
        }
      }
      if (s[i] == ' ' || s[i] == '\t') break;
      tok.push_back(s[i++]);
    }
    if (!tok.empty()) tokens.push_back(std::move(tok));
  }
  return tokens;
}

// Finds first unescaped ':' in a Ninja build line.
size_t findUnescapedColon(std::string_view line, size_t start) {
  for (size_t i = start; i < line.size(); ++i) {
    if (line[i] == '$' && i + 1 < line.size()) {
      ++i;
      continue;
    }
    if (line[i] == ':') return i;
  }
  return std::string_view::npos;
}

// Reads one logical Ninja line (joining `$\n` continuations) from buffer `data` starting at `pos`.
bool nextNinjaLogicalLine(std::string_view data, size_t& pos, std::string& out) {
  if (pos >= data.size()) return false;
  out.clear();
  while (pos < data.size()) {
    size_t nl = data.find('\n', pos);
    size_t line_end = (nl == std::string_view::npos) ? data.size() : nl;
    size_t content_end = line_end;
    if (content_end > pos && data[content_end - 1] == '\r') --content_end;

    std::string_view seg = data.substr(pos, content_end - pos);
    pos = (nl == std::string_view::npos) ? data.size() : (nl + 1);

    // Check trailing odd number of '$' indicating line continuation.
    size_t dollars = 0;
    while (dollars < seg.size() && seg[seg.size() - 1 - dollars] == '$') ++dollars;
    bool cont = (dollars % 2 == 1);
    if (cont) {
      seg.remove_suffix(1);
      out.append(seg);
      // Ninja skips leading whitespace on continuation lines.
      while (pos < data.size() && (data[pos] == ' ' || data[pos] == '\t')) ++pos;
    } else {
      out.append(seg);
      break;
    }
  }
  return true;
}

struct NinjaLinkEdge {
  std::string output;
  std::string rule;
  std::vector<std::string> explicit_inputs;
  std::unordered_map<std::string, std::string> bindings;
};

struct NinjaFileScanResult {
  std::vector<std::string> subninjas;
  std::unordered_map<std::string, std::vector<std::string>> phony_edges;
  std::vector<NinjaLinkEdge> link_edges;
};

bool isLinkRuleName(std::string_view rule) {
  return rule == "link" || rule == "solink" || rule == "solink_module" ||
         util::endsWith(rule, "_link") || util::endsWith(rule, "_solink");
}

// Parses a Ninja file, optionally only collecting link edges matching `wanted_targets`
// (or all link edges if `wanted_targets` is nullptr).
Error parseNinjaFile(const std::string& path,
                     const std::unordered_set<std::string>* wanted_targets,
                     bool collect_subninjas,
                     bool collect_phonies,
                     NinjaFileScanResult& out) {
  auto content_res = util::readFileToString(path);
  if (!content_res) return content_res.error();
  const std::string& data = content_res.value();

  size_t pos = 0;
  std::string line;
  bool capturing_bindings = false;
  NinjaLinkEdge* active_edge = nullptr;

  while (nextNinjaLogicalLine(data, pos, line)) {
    if (line.empty()) {
      capturing_bindings = false;
      active_edge = nullptr;
      continue;
    }
    if (line[0] == '#') continue;

    if (line[0] == ' ' || line[0] == '\t') {
      if (capturing_bindings && active_edge != nullptr) {
        size_t eq = line.find('=');
        if (eq != std::string::npos) {
          std::string key(util::trim(std::string_view(line).substr(0, eq)));
          std::string val(util::trim(std::string_view(line).substr(eq + 1)));
          active_edge->bindings[std::move(key)] = unescapeNinjaToken(val);
        }
      }
      continue;
    }

    capturing_bindings = false;
    active_edge = nullptr;

    if (collect_subninjas && util::startsWith(line, "subninja ")) {
      std::string sub = unescapeNinjaToken(util::trim(std::string_view(line).substr(9)));
      if (!sub.empty()) out.subninjas.push_back(std::move(sub));
      continue;
    }

    if (util::startsWith(line, "build ")) {
      size_t colon = findUnescapedColon(line, 6);
      if (colon == std::string_view::npos) continue;

      std::string_view lhs = std::string_view(line).substr(6, colon - 6);
      std::string_view rhs = util::trim(std::string_view(line).substr(colon + 1));

      // Extract rule name (first token of rhs).
      size_t sp = 0;
      while (sp < rhs.size() && rhs[sp] != ' ' && rhs[sp] != '\t') ++sp;
      std::string_view rule = rhs.substr(0, sp);
      std::string_view rest = (sp < rhs.size()) ? rhs.substr(sp + 1) : std::string_view{};

      if (collect_phonies && rule == "phony") {
        auto outputs = splitNinjaTokens(lhs);
        // Stop inputs at `|` or `||`, falling back to order-only if explicit is empty.
        auto all_rhs = splitNinjaTokens(rest);
        std::vector<std::string> explicit_deps;
        std::vector<std::string> fallback_deps;
        bool after_pipe = false;
        for (const auto& t : all_rhs) {
          if (t == "|" || t == "||") {
            after_pipe = true;
            continue;
          }
          if (!after_pipe) explicit_deps.push_back(t);
          else fallback_deps.push_back(t);
        }
        auto& deps = explicit_deps.empty() ? fallback_deps : explicit_deps;
        for (const auto& o : outputs) {
          if (o == "|") break;
          out.phony_edges[o] = deps;
        }
        continue;
      }

      if (isLinkRuleName(rule)) {
        auto outputs = splitNinjaTokens(lhs);
        std::string matched_output;
        for (const auto& o : outputs) {
          if (o == "|") break;
          if (!wanted_targets || wanted_targets->count(o) > 0 ||
              wanted_targets->count(util::normalizePath(o)) > 0) {
            matched_output = o;
            break;
          }
        }
        if (matched_output.empty()) continue;

        NinjaLinkEdge edge;
        edge.output = std::move(matched_output);
        edge.rule = std::string(rule);

        // Extract explicit inputs ONLY (stop at first `|` or `||`!).
        auto toks = splitNinjaTokens(rest);
        for (const auto& t : toks) {
          if (t == "|" || t == "||") break;
          edge.explicit_inputs.push_back(t);
        }
        out.link_edges.push_back(std::move(edge));
        active_edge = &out.link_edges.back();
        capturing_bindings = true;
      }
    }
  }
  return Error::success();
}

// Fast substring pre-filter before fully parsing a subninja file.
bool fileMightDefineTarget(const std::string& path,
                           const std::vector<std::string>& needles) {
  auto content_res = util::readFileToString(path);
  if (!content_res) return false;
  const std::string& data = content_res.value();
  for (const auto& needle : needles) {
    if (data.find(needle) != std::string::npos) return true;
  }
  return false;
}

// ============================================================================
// Scanning Data Structures (Phase 1 -> Phase 2 -> Phase 3/4)
// ============================================================================

struct ExpandedUnit {
  uint32_t unit_id = 0;           // Deterministic link order for this .o / archive member
  std::string display_path;       // Path stored in manifest (relative to base_dir if possible)
  std::string abs_path;           // Absolute path on disk for reading
  std::string member_name;        // Non-empty only for regular .a / .rlib members
  uint64_t member_offset = 0;     // Byte offset within archive (0 for standalone/thin)
  uint64_t member_size = 0;       // Byte size within archive (0 for standalone/thin)
  uint32_t archive_buf_idx = UINT32_MAX;  // Index into mapped archive buffers (regular .a/.rlib)
  uint32_t base_flags = kModFlagNone;
  bool is_direct = true;          // Eagerly active (direct .o or --whole-archive)
  uint32_t group_id = 0;
  // Incremental scan-cache metadata
  bool has_stat = false;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  uint64_t file_size = 0;
  uint32_t cache_unit_idx = UINT32_MAX;  // Pre-resolved regular-archive member index in ScanCache
};

struct DefinedSym {
  std::string_view name;
  uint64_t name_hash = 0;  // Non-zero xxhash64(name)
  LinkageKind linkage = LinkageKind::External;
  SymbolKind kind = SymbolKind::Unknown;
  uint16_t flags = kSymFlagNone;
  int32_t comdat_idx = -1;
};

struct UndefSym {
  std::string_view name;
  uint64_t name_hash = 0;  // Non-zero xxhash64(name)
  bool is_weak = false;
};

struct ScannedModule {
  uint32_t raw_idx = 0;
  uint32_t unit_id = 0;
  uint32_t sub_module_index = 0;
  std::string canonical_id;
  std::string file_path;
  std::string member_name;
  uint64_t member_offset = 0;
  uint64_t member_size = 0;
  ManifestModuleKind kind = ManifestModuleKind::Bitcode;
  uint32_t flags = kModFlagNone;
  bool is_direct = true;
  uint32_t group_id = 0;
  uint8_t sha256[32] = {};

  std::vector<std::string_view> comdat_names;
  std::vector<DefinedSym> defs;
  std::vector<UndefSym> undefs;
  std::vector<uint32_t> ctor_priorities;
  bool has_llvm_global_ctors = false;
  bool ctor_prios_extracted = false;
  std::vector<std::string_view> custom_sections_defined;
};

struct UnitScanOutcome {
  std::vector<ScannedModule> modules;
  uint64_t bitcode_modules = 0;
  uint64_t split_lto_submodules = 0;
  uint64_t native_elf_objects = 0;
  bool cache_hit = false;
  uint32_t prev_cache_unit_idx = UINT32_MAX;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  uint64_t file_size = 0;
  bool has_stat = false;
  std::string error_msg;
};

// Extracts exact ctor priorities from llvm.global_ctors in a lazy bitcode module
// (never parses function bodies!).
std::vector<uint32_t> extractBitcodeCtorPriorities(llvm::MemoryBufferRef bc_buf,
                                                   uint32_t sub_module_index) {
  std::vector<uint32_t> prios;
  auto bms_or_err = llvm::getBitcodeModuleList(bc_buf);
  if (!bms_or_err) {
    llvm::consumeError(bms_or_err.takeError());
    return {65535u};
  }
  if (sub_module_index >= bms_or_err->size()) {
    return {65535u};
  }
  llvm::LLVMContext ctx;
  auto mod_or_err = (*bms_or_err)[sub_module_index].getLazyModule(
      ctx, /*ShouldLazyLoadMetadata=*/true, /*IsImporting=*/false);
  if (!mod_or_err) {
    llvm::consumeError(mod_or_err.takeError());
    return {65535u};
  }
  llvm::Module& M = **mod_or_err;
  llvm::GlobalVariable* ctors = M.getGlobalVariable("llvm.global_ctors");
  if (!ctors || !ctors->hasInitializer()) {
    return {65535u};
  }
  auto* arr = llvm::dyn_cast<llvm::ConstantArray>(ctors->getInitializer());
  if (!arr) return {65535u};
  for (unsigned i = 0; i < arr->getNumOperands(); ++i) {
    auto* entry = llvm::dyn_cast<llvm::ConstantStruct>(arr->getOperand(i));
    if (!entry || entry->getNumOperands() < 2) continue;
    // Skip null ctor entries (LLVM pads deleted entries with null function pointers).
    if (llvm::isa<llvm::ConstantPointerNull>(entry->getOperand(1))) continue;
    if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(entry->getOperand(0))) {
      prios.push_back(static_cast<uint32_t>(ci->getZExtValue()));
    } else {
      prios.push_back(65535u);
    }
  }
  if (prios.empty()) return {};
  std::sort(prios.begin(), prios.end());
  prios.erase(std::unique(prios.begin(), prios.end()), prios.end());
  return prios;
}

std::string makeCanonicalId(const ExpandedUnit& unit, uint32_t sub_idx) {
  if ((unit.base_flags & kModFlagIsArchiveMember) && !unit.member_name.empty()) {
    return unit.display_path + "(" + unit.member_name + ")#" + std::to_string(sub_idx);
  }
  return unit.display_path + "#" + std::to_string(sub_idx);
}

inline std::string_view saveSv(llvm::StringSaver& saver, std::string_view s) {
  if (s.empty()) return {};
  llvm::StringRef saved = saver.save(llvm::StringRef(s.data(), s.size()));
  return std::string_view(saved.data(), saved.size());
}

inline uint64_t symHashNonZero(std::string_view s) {
  uint64_t h = xxhash64(s);
  return h == 0 ? 1 : h;
}

// Scans a bitcode MemoryBufferRef (raw .bc/.o OR extracted .llvmbc/.llvm.lto payload).
// Uses zero-copy direct irsymtab::Reader when version matches (no upgrade / no IR parse!).
bool scanBitcodePayload(llvm::MemoryBufferRef bc_buf,
                        const ExpandedUnit& unit,
                        ManifestModuleKind mod_kind,
                        const uint8_t sha256[32],
                        llvm::StringSaver& saver,
                        UnitScanOutcome& out) {
  auto bfc_or_err = llvm::getBitcodeFileContents(bc_buf);
  if (!bfc_or_err) {
    out.error_msg = llvm::toString(bfc_or_err.takeError());
    return false;
  }
  llvm::BitcodeFileContents& bfc = *bfc_or_err;
  if (bfc.Mods.empty()) return true;

  // Fast path: directly attach irsymtab::Reader if embedded symtab matches format version 3
  // and module count — completely bypasses producer-string mismatch upgrades between
  // Chromium Clang 23, Rust 1.95, and llvm-23-install!
  llvm::irsymtab::FileContents owned_fc;
  llvm::irsymtab::Reader reader;
  bool used_fast_path = false;

  if (!bfc.StrtabForSymtab.empty() &&
      bfc.Symtab.size() >= sizeof(llvm::irsymtab::storage::Header)) {
    const auto* hdr = reinterpret_cast<const llvm::irsymtab::storage::Header*>(
        bfc.Symtab.data());
    if (hdr->Version == llvm::irsymtab::storage::Header::kCurrentVersion) {
      llvm::irsymtab::Reader direct_reader(bfc.Symtab, bfc.StrtabForSymtab);
      if (direct_reader.getNumModules() == bfc.Mods.size()) {
        reader = direct_reader;
        used_fast_path = true;
      }
    }
  }

  if (!used_fast_path) {
    auto fc_or_err = llvm::irsymtab::readBitcode(bfc);
    if (fc_or_err) {
      owned_fc = std::move(*fc_or_err);
      reader = owned_fc.TheReader;
    } else {
      // Fallback for hand-assembled .bc lacking target datalayout or triple:
      llvm::consumeError(fc_or_err.takeError());
      llvm::LLVMContext ctx;
      std::vector<std::unique_ptr<llvm::Module>> owned_mods;
      std::vector<llvm::Module*> mod_ptrs;
      for (auto& bm : bfc.Mods) {
        auto m_or_err = bm.getLazyModule(ctx, /*ShouldLazyLoadMetadata=*/true,
                                         /*IsImporting=*/false);
        if (!m_or_err) {
          out.error_msg = llvm::toString(m_or_err.takeError());
          return false;
        }
        if ((*m_or_err)->getTargetTriple().empty()) {
          (*m_or_err)->setTargetTriple(llvm::Triple("x86_64-unknown-linux-gnu"));
        }
        if ((*m_or_err)->getDataLayoutStr().empty()) {
          (*m_or_err)->setDataLayout(
              "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128");
        }
        mod_ptrs.push_back(m_or_err->get());
        owned_mods.push_back(std::move(*m_or_err));
      }
      llvm::StringTableBuilder stb(llvm::StringTableBuilder::RAW);
      llvm::BumpPtrAllocator alloc;
      if (auto err = llvm::irsymtab::build(mod_ptrs, owned_fc.Symtab, stb, alloc)) {
        out.error_msg = llvm::toString(std::move(err));
        return false;
      }
      stb.finalizeInOrder();
      owned_fc.Strtab.resize(stb.getSize());
      stb.write(reinterpret_cast<uint8_t*>(owned_fc.Strtab.data()));
      owned_fc.TheReader = {
          llvm::StringRef(owned_fc.Symtab.data(), owned_fc.Symtab.size()),
          llvm::StringRef(owned_fc.Strtab.data(), owned_fc.Strtab.size())};
      reader = owned_fc.TheReader;
    }
  }

  const size_t num_mods = reader.getNumModules();
  const bool is_split = (num_mods > 1);
  auto comdat_table = reader.getComdatTable();

  for (size_t m = 0; m < num_mods; ++m) {
    ScannedModule sm;
    sm.unit_id = unit.unit_id;
    sm.sub_module_index = static_cast<uint32_t>(m);
    sm.canonical_id = makeCanonicalId(unit, static_cast<uint32_t>(m));
    sm.file_path = unit.display_path;
    sm.member_name = unit.member_name;
    sm.member_offset = unit.member_offset;
    sm.member_size = unit.member_size;
    sm.kind = mod_kind;
    sm.flags = unit.base_flags | (is_split ? kModFlagIsSplitLtoUnit : 0u);
    sm.is_direct = unit.is_direct;
    sm.group_id = unit.group_id;
    std::memcpy(sm.sha256, sha256, 32);

    sm.comdat_names.reserve(comdat_table.size());
    for (const auto& c : comdat_table) {
      sm.comdat_names.push_back(saveSv(saver, std::string_view(c.first.data(), c.first.size())));
    }

    std::unordered_set<std::string_view> custom_secs_seen;

    for (const llvm::irsymtab::Symbol& sym : reader.module_symbols(static_cast<unsigned>(m))) {
      llvm::StringRef name_ref = sym.getName();
      if (name_ref.empty()) continue;
      std::string_view name(name_ref.data(), name_ref.size());

      if (!sym.isUndefined()) {
        // Detect constructors/destructors even on format-specific symbols (llvm.global_ctors!).
        if (name == "llvm.global_ctors") {
          sm.has_llvm_global_ctors = true;
          sm.flags |= kModFlagHasCtors;
          continue;
        }
        if (name == "llvm.global_dtors") {
          sm.flags |= kModFlagHasDtors;
          continue;
        }

        llvm::StringRef sec_ref = sym.getSectionName();
        if (!sec_ref.empty()) {
          std::string_view sec(sec_ref.data(), sec_ref.size());
          if (auto prio = parseInitArrayPriority(sec)) {
            sm.flags |= kModFlagHasCtors;
            sm.ctor_priorities.push_back(*prio);
          } else if (isDtorSection(sec)) {
            sm.flags |= kModFlagHasDtors;
          } else if (isValidCIdentifier(sec) || !isStandardSectionName(sec)) {
            if (custom_secs_seen.insert(sec).second) {
              sm.custom_sections_defined.push_back(saveSv(saver, sec));
              sm.flags |= kModFlagHasCustomSection;
            }
          }
        }

        if (!sym.isGlobal() || sym.isFormatSpecific()) continue;

        DefinedSym d;
        d.name = saveSv(saver, name);
        d.name_hash = symHashNonZero(d.name);
        d.comdat_idx = sym.getComdatIndex();

        uint16_t sflags = kSymFlagNone;
        if (sym.isCommon()) {
          d.linkage = LinkageKind::Common;
          sflags |= kSymFlagCommon;
        } else if (sym.isWeak()) {
          if (sym.canBeOmittedFromSymbolTable()) {
            d.linkage = LinkageKind::LinkOnceODR;
          } else if (d.comdat_idx >= 0) {
            d.linkage = LinkageKind::WeakODR;
          } else {
            d.linkage = LinkageKind::Weak;
          }
          sflags |= kSymFlagWeak;
        } else {
          d.linkage = LinkageKind::External;
        }

        // Module-level inline asm symbols (`getIRName().empty()`) are unconditionally
        // marked SF_Executable by LLVM's ModuleSymbolTable (even for asm data!) and are
        // NOT rewritten to `$llvmvm_vN` by HotswapRewritePass; never classify them as
        // lazy-stubbable SymbolKind::Function.
        const bool is_module_asm = sym.getIRName().empty();
        const bool is_ir_exec = sym.isExecutable() && !is_module_asm;

        if (sym.isTLS()) sflags |= kSymFlagTls;
        if (is_ir_exec) sflags |= kSymFlagFunction;
        if (d.comdat_idx >= 0) sflags |= kSymFlagComdat;
        if (sym.isIndirect()) sflags |= kSymFlagAlias;

        d.flags = sflags;
        d.kind = is_module_asm
                     ? SymbolKind::Unknown
                     : classifySymbolKind(name, is_ir_exec, sym.isTLS(), sym.isIndirect());
        sm.defs.push_back(d);
      } else {
        if (sym.isFormatSpecific()) continue;
        std::string_view uname = saveSv(saver, name);
        sm.undefs.push_back({uname, symHashNonZero(uname), sym.isWeak()});
      }
    }

    out.bitcode_modules++;
    if (is_split) out.split_lto_submodules++;
    sm.ctor_prios_extracted = !sm.has_llvm_global_ctors;
    out.modules.push_back(std::move(sm));
  }
  return true;
}

// Scans a native ELF relocatable object; first checks for embedded .llvm.lto / .llvmbc bitcode.
bool scanElfPayload(llvm::MemoryBufferRef raw_buf,
                    const ExpandedUnit& unit,
                    const uint8_t sha256[32],
                    llvm::StringSaver& saver,
                    UnitScanOutcome& out) {
  auto obj_or_err = llvm::object::ObjectFile::createELFObjectFile(raw_buf);
  if (!obj_or_err) {
    out.error_msg = llvm::toString(obj_or_err.takeError());
    return false;
  }
  auto* elf_obj = llvm::dyn_cast<llvm::object::ELFObjectFileBase>(obj_or_err->get());
  if (!elf_obj) {
    out.error_msg = "Object is not an ELFObjectFileBase";
    return false;
  }

  // Check for embedded bitcode (.llvm.lto or .llvmbc).
  for (const llvm::object::SectionRef& sec : elf_obj->sections()) {
    auto name_or_err = sec.getName();
    if (!name_or_err) {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    llvm::StringRef sname = *name_or_err;
    if (sname == ".llvm.lto" || sname == ".llvmbc") {
      auto contents_or_err = sec.getContents();
      if (!contents_or_err) {
        llvm::consumeError(contents_or_err.takeError());
        continue;
      }
      if (contents_or_err->size() > 4 &&
          llvm::identify_magic(*contents_or_err) == llvm::file_magic::bitcode) {
        llvm::MemoryBufferRef emb_buf(*contents_or_err, unit.display_path);
        UnitScanOutcome emb_out;
        if (scanBitcodePayload(emb_buf, unit, ManifestModuleKind::EmbeddedBitcode, sha256, saver,
                               emb_out)) {
          out.modules = std::move(emb_out.modules);
          out.bitcode_modules = emb_out.bitcode_modules;
          out.split_lto_submodules = emb_out.split_lto_submodules;
          out.native_elf_objects = emb_out.native_elf_objects;
          out.error_msg = std::move(emb_out.error_msg);
          return true;
        }
      }
    }
  }

  // Pure native ELF object (.S assembly, libclang_rt.builtins.a, etc.)
  ScannedModule sm;
  sm.unit_id = unit.unit_id;
  sm.sub_module_index = 0;
  sm.canonical_id = makeCanonicalId(unit, 0);
  sm.file_path = unit.display_path;
  sm.member_name = unit.member_name;
  sm.member_offset = unit.member_offset;
  sm.member_size = unit.member_size;
  sm.kind = ManifestModuleKind::NativeElf;
  sm.flags = unit.base_flags;
  sm.is_direct = unit.is_direct;
  sm.group_id = unit.group_id;
  std::memcpy(sm.sha256, sha256, 32);

  // Map ELF section index -> COMDAT index via SHT_GROUP sections (for ELF64LE).
  std::unordered_map<uint64_t, int32_t> sec_to_comdat;
  if (auto* elf64le = llvm::dyn_cast<llvm::object::ELF64LEObjectFile>(elf_obj)) {
    const auto& ef = elf64le->getELFFile();
    auto secs_or_err = ef.sections();
    if (secs_or_err) {
      auto symtab_shdr_idx_opt = [&]() -> std::optional<const llvm::object::ELF64LE::Shdr*> {
        for (const auto& sh : *secs_or_err) {
          if (sh.sh_type == llvm::ELF::SHT_SYMTAB) return &sh;
        }
        return std::nullopt;
      }();
      llvm::StringRef strtab;
      llvm::ArrayRef<llvm::object::ELF64LE::Sym> syms;
      if (symtab_shdr_idx_opt) {
        if (auto s = ef.symbols(*symtab_shdr_idx_opt)) syms = *s;
        if (auto st = ef.getStringTableForSymtab(**symtab_shdr_idx_opt)) strtab = *st;
      }

      for (const auto& sh : *secs_or_err) {
        if (sh.sh_type != llvm::ELF::SHT_GROUP) continue;
        auto entries_or_err = ef.template getSectionContentsAsArray<llvm::object::ELF64LE::Word>(sh);
        if (!entries_or_err) {
          llvm::consumeError(entries_or_err.takeError());
          continue;
        }
        auto entries = *entries_or_err;
        if (entries.size() < 2 || (entries[0] & llvm::ELF::GRP_COMDAT) == 0) continue;

        std::string group_name;
        if (sh.sh_info < syms.size()) {
          if (auto nm = syms[sh.sh_info].getName(strtab)) {
            group_name = nm->str();
          }
        }
        if (group_name.empty()) continue;

        int32_t cidx = static_cast<int32_t>(sm.comdat_names.size());
        sm.comdat_names.push_back(saveSv(saver, group_name));
        for (size_t k = 1; k < entries.size(); ++k) {
          sec_to_comdat[static_cast<uint64_t>(entries[k])] = cidx;
        }
      }
    } else {
      llvm::consumeError(secs_or_err.takeError());
    }
  }

  // Scan ELF sections for .init_array*, .fini_array*, and custom sections.
  std::unordered_set<std::string_view> custom_secs_seen;
  for (const llvm::object::SectionRef& sec : elf_obj->sections()) {
    llvm::object::ELFSectionRef esec(sec);
    auto name_or_err = sec.getName();
    if (!name_or_err) {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    std::string_view sname(name_or_err->data(), name_or_err->size());
    uint64_t sz = sec.getSize();
    if (sz == 0) continue;

    if (auto prio = parseInitArrayPriority(sname)) {
      sm.flags |= kModFlagHasCtors;
      sm.ctor_priorities.push_back(*prio);
    } else if (isDtorSection(sname)) {
      sm.flags |= kModFlagHasDtors;
    } else if ((esec.getFlags() & llvm::ELF::SHF_ALLOC) != 0 &&
               (isValidCIdentifier(sname) || !isStandardSectionName(sname))) {
      if (custom_secs_seen.insert(sname).second) {
        sm.custom_sections_defined.push_back(saveSv(saver, sname));
        sm.flags |= kModFlagHasCustomSection;
      }
    }
  }

  // Scan ELF symbol table.
  for (const llvm::object::ELFSymbolRef& sym : elf_obj->symbols()) {
    uint8_t binding = sym.getBinding();
    if (binding == llvm::ELF::STB_LOCAL) continue;

    uint8_t elf_type = sym.getELFType();
    if (elf_type == llvm::ELF::STT_SECTION || elf_type == llvm::ELF::STT_FILE) continue;

    auto name_or_err = sym.getName();
    if (!name_or_err) {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    std::string_view name(name_or_err->data(), name_or_err->size());
    if (name.empty()) continue;

    auto flags_or_err = sym.getFlags();
    if (!flags_or_err) {
      llvm::consumeError(flags_or_err.takeError());
      continue;
    }
    uint32_t sflags_raw = *flags_or_err;

    if (sflags_raw & llvm::object::BasicSymbolRef::SF_Undefined) {
      std::string_view uname = saveSv(saver, name);
      sm.undefs.push_back({uname, symHashNonZero(uname), binding == llvm::ELF::STB_WEAK});
      continue;
    }

    DefinedSym d;
    d.name = saveSv(saver, name);
    d.name_hash = symHashNonZero(d.name);
    uint16_t sflags = kSymFlagNone;

    if (sflags_raw & llvm::object::BasicSymbolRef::SF_Common) {
      d.linkage = LinkageKind::Common;
      sflags |= kSymFlagCommon;
    } else if (binding == llvm::ELF::STB_WEAK || binding == llvm::ELF::STB_GNU_UNIQUE) {
      d.linkage = LinkageKind::Weak;
      sflags |= kSymFlagWeak;
    } else {
      d.linkage = LinkageKind::External;
    }

    bool is_tls = (elf_type == llvm::ELF::STT_TLS);
    bool is_ifunc = (elf_type == llvm::ELF::STT_GNU_IFUNC);
    bool is_func = (elf_type == llvm::ELF::STT_FUNC);
    if (is_tls) sflags |= (kSymFlagTls | kSymFlagNativeTls);
    if (is_func) sflags |= kSymFlagFunction;

    auto sec_or_err = sym.getSection();
    if (sec_or_err) {
      if (*sec_or_err != elf_obj->section_end()) {
        uint64_t sidx = (*sec_or_err)->getIndex();
        auto it = sec_to_comdat.find(sidx);
        if (it != sec_to_comdat.end()) {
          d.comdat_idx = it->second;
          sflags |= kSymFlagComdat;
        }
      }
    } else {
      llvm::consumeError(sec_or_err.takeError());
    }

    d.flags = sflags;
    d.kind = is_ifunc ? SymbolKind::Unknown
                      : classifySymbolKind(name, is_func, is_tls, false);
    sm.defs.push_back(std::move(d));
  }

  out.native_elf_objects++;
  sm.ctor_prios_extracted = true;
  out.modules.push_back(std::move(sm));
  return true;
}

// Scans textual LLVM IR (.ll) by parsing into a temporary LLVMContext and building an IRSymtab.
bool scanTextualIRPayload(llvm::MemoryBufferRef raw_buf,
                          const ExpandedUnit& unit,
                          const uint8_t sha256[32],
                          llvm::StringSaver& saver,
                          UnitScanOutcome& out) {
  llvm::LLVMContext ctx;
  llvm::SMDiagnostic diag;
  auto mod = llvm::parseAssembly(raw_buf, diag, ctx);
  if (!mod) {
    out.error_msg = "Failed to parse textual IR '" + unit.display_path + "': " +
                    diag.getMessage().str();
    return false;
  }
  if (mod->getTargetTriple().empty()) {
    mod->setTargetTriple(llvm::Triple("x86_64-unknown-linux-gnu"));
  }
  if (mod->getDataLayoutStr().empty()) {
    mod->setDataLayout(
        "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128");
  }

  llvm::SmallVector<char, 0> symtab;
  llvm::StringTableBuilder strtab_builder(llvm::StringTableBuilder::RAW);
  llvm::BumpPtrAllocator alloc;
  llvm::Module* mod_ptr = mod.get();
  if (auto err = llvm::irsymtab::build({mod_ptr}, symtab, strtab_builder, alloc)) {
    out.error_msg = llvm::toString(std::move(err));
    return false;
  }
  strtab_builder.finalizeInOrder();
  llvm::SmallVector<char, 0> strtab(strtab_builder.getSize());
  strtab_builder.write(reinterpret_cast<uint8_t*>(strtab.data()));

  llvm::irsymtab::Reader reader(
      llvm::StringRef(symtab.data(), symtab.size()),
      llvm::StringRef(strtab.data(), strtab.size()));
  auto comdat_table = reader.getComdatTable();

  ScannedModule sm;
  sm.unit_id = unit.unit_id;
  sm.sub_module_index = 0;
  sm.canonical_id = makeCanonicalId(unit, 0);
  sm.file_path = unit.display_path;
  sm.member_name = unit.member_name;
  sm.member_offset = unit.member_offset;
  sm.member_size = unit.member_size;
  sm.kind = ManifestModuleKind::Bitcode;
  sm.flags = unit.base_flags;
  sm.is_direct = unit.is_direct;
  sm.group_id = unit.group_id;
  std::memcpy(sm.sha256, sha256, 32);

  for (const auto& c : comdat_table) {
    sm.comdat_names.push_back(saveSv(saver, std::string_view(c.first.data(), c.first.size())));
  }

  // Extract exact priorities directly from llvm.global_ctors while Module is in memory.
  if (auto* ctors = mod->getGlobalVariable("llvm.global_ctors");
      ctors && ctors->hasInitializer()) {
    if (auto* arr = llvm::dyn_cast<llvm::ConstantArray>(ctors->getInitializer())) {
      for (unsigned i = 0; i < arr->getNumOperands(); ++i) {
        auto* entry = llvm::dyn_cast<llvm::ConstantStruct>(arr->getOperand(i));
        if (!entry || entry->getNumOperands() < 2) continue;
        if (llvm::isa<llvm::ConstantPointerNull>(entry->getOperand(1))) continue;
        sm.flags |= kModFlagHasCtors;
        if (auto* ci = llvm::dyn_cast<llvm::ConstantInt>(entry->getOperand(0))) {
          sm.ctor_priorities.push_back(static_cast<uint32_t>(ci->getZExtValue()));
        } else {
          sm.ctor_priorities.push_back(65535u);
        }
      }
    }
  }
  if (mod->getGlobalVariable("llvm.global_dtors") != nullptr) {
    sm.flags |= kModFlagHasDtors;
  }

  std::unordered_set<std::string_view> custom_secs_seen;
  for (const llvm::irsymtab::Symbol& sym : reader.module_symbols(0)) {
    llvm::StringRef name_ref = sym.getName();
    if (name_ref.empty()) continue;
    std::string_view name(name_ref.data(), name_ref.size());

    if (!sym.isUndefined()) {
      llvm::StringRef sec_ref = sym.getSectionName();
      if (!sec_ref.empty()) {
        std::string_view sec(sec_ref.data(), sec_ref.size());
        if (auto prio = parseInitArrayPriority(sec)) {
          sm.flags |= kModFlagHasCtors;
          sm.ctor_priorities.push_back(*prio);
        } else if (isDtorSection(sec)) {
          sm.flags |= kModFlagHasDtors;
        } else if (isValidCIdentifier(sec) || !isStandardSectionName(sec)) {
          if (custom_secs_seen.insert(sec).second) {
            sm.custom_sections_defined.push_back(saveSv(saver, sec));
            sm.flags |= kModFlagHasCustomSection;
          }
        }
      }

      if (!sym.isGlobal() || sym.isFormatSpecific()) continue;

      DefinedSym d;
      d.name = saveSv(saver, name);
      d.name_hash = symHashNonZero(d.name);
      d.comdat_idx = sym.getComdatIndex();
      uint16_t sflags = kSymFlagNone;
      if (sym.isCommon()) {
        d.linkage = LinkageKind::Common;
        sflags |= kSymFlagCommon;
      } else if (sym.isWeak()) {
        d.linkage = sym.canBeOmittedFromSymbolTable()
                        ? LinkageKind::LinkOnceODR
                        : (d.comdat_idx >= 0 ? LinkageKind::WeakODR : LinkageKind::Weak);
        sflags |= kSymFlagWeak;
      } else {
        d.linkage = LinkageKind::External;
      }
      const bool is_module_asm = sym.getIRName().empty();
      const bool is_ifunc = !is_module_asm && mod->getNamedIFunc(sym.getIRName()) != nullptr;
      const bool is_ir_exec = sym.isExecutable() && !is_module_asm && !is_ifunc;
      if (sym.isTLS()) sflags |= kSymFlagTls;
      if (is_ir_exec) sflags |= kSymFlagFunction;
      if (d.comdat_idx >= 0) sflags |= kSymFlagComdat;
      if (sym.isIndirect()) sflags |= kSymFlagAlias;
      d.flags = sflags;
      d.kind = (is_module_asm || is_ifunc)
                   ? SymbolKind::Unknown
                   : classifySymbolKind(name, is_ir_exec, sym.isTLS(), sym.isIndirect());
      sm.defs.push_back(d);
    } else {
      if (sym.isFormatSpecific()) continue;
      std::string_view uname = saveSv(saver, name);
      sm.undefs.push_back({uname, symHashNonZero(uname), sym.isWeak()});
    }
  }

  out.bitcode_modules++;
  sm.ctor_prios_extracted = true;
  out.modules.push_back(std::move(sm));
  return true;
}

// ============================================================================
// Fast Flat Open-Addressed String Pool (zero per-string heap allocations)
// ============================================================================

class StringPool {
 public:
  StringPool() {
    blob_.reserve(1024 * 64);
    blob_.push_back('\0');  // Offset 0 is always "".
    buckets_.resize(4096);
    std::memset(buckets_.data(), 0, buckets_.size() * sizeof(Bucket));
  }

  void reserveBytes(size_t bytes) {
    if (bytes > blob_.capacity()) blob_.reserve(bytes);
  }

  void reserveStrings(size_t count) {
    size_t want = 4096;
    while (want < count * 2) want <<= 1;
    if (want > buckets_.size()) rehash(want);
  }

  uint32_t intern(std::string_view s, uint64_t precomputed_hash = 0) {
    if (s.empty()) return 0u;
    if ((count_ + 1) * 2 > buckets_.size()) {
      rehash(buckets_.size() * 2);
    }
    const uint64_t h = precomputed_hash ? precomputed_hash : hashNonZero(s);
    const size_t mask = buckets_.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Bucket& b = buckets_[idx];
      if (b.hash == 0) {
        uint32_t off = static_cast<uint32_t>(blob_.size());
        blob_.append(s.data(), s.size());
        blob_.push_back('\0');
        b.hash = h;
        b.off = off;
        b.len = static_cast<uint32_t>(s.size());
        ++count_;
        return off;
      }
      if (b.hash == h && b.len == s.size() &&
          std::memcmp(blob_.data() + b.off, s.data(), b.len) == 0) {
        return b.off;
      }
      idx = (idx + 1) & mask;
    }
  }

  // Appends a known-unique string without hashing or touching `buckets_`.
  uint32_t appendUnique(std::string_view s) {
    if (s.empty()) return 0u;
    uint32_t off = static_cast<uint32_t>(blob_.size());
    blob_.append(s.data(), s.size());
    blob_.push_back('\0');
    return off;
  }

  void seedFromRaw(std::string_view raw) {
    blob_.assign(raw.data(), raw.size());
  }

  const std::string& data() const { return blob_; }

 private:
  struct Bucket {
    uint64_t hash;
    uint32_t off;
    uint32_t len;
  };

  static uint64_t hashNonZero(std::string_view s) {
    uint64_t h = xxhash64(s);
    return h == 0 ? 1 : h;
  }

  void rehash(size_t new_cap) {
    std::vector<Bucket> next(new_cap);
    std::memset(next.data(), 0, next.size() * sizeof(Bucket));
    const size_t mask = new_cap - 1;
    for (const auto& b : buckets_) {
      if (b.hash == 0) continue;
      size_t idx = static_cast<size_t>(b.hash) & mask;
      while (next[idx].hash != 0) idx = (idx + 1) & mask;
      next[idx] = b;
    }
    buckets_.swap(next);
  }

  std::string blob_;
  std::vector<Bucket> buckets_;
  size_t count_ = 0;
};

// Lightweight flat open-addressed map keyed by string_view (no per-entry heap allocs).
// Keys must outlive the map (they point directly into ScannedModule strings).
template <typename ValT>
class FlatSvMap {
 public:
  struct Entry {
    uint64_t hash = 0;  // 0 = empty bucket
    std::string_view key;
    ValT val{};
  };

  void reserve(size_t expected) {
    size_t want = 64;
    while (want < expected * 2) want <<= 1;
    if (want > table_.size()) rehash(want);
  }

  Entry* find(std::string_view key, uint64_t h) {
    if (table_.empty()) return nullptr;
    const size_t mask = table_.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Entry& e = table_[idx];
      if (e.hash == 0) return nullptr;
      if (e.hash == h && e.key == key) return &e;
      idx = (idx + 1) & mask;
    }
  }

  Entry* find(std::string_view key) { return find(key, hashNonZero(key)); }

  const Entry* find(std::string_view key, uint64_t h) const {
    if (table_.empty()) return nullptr;
    const size_t mask = table_.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      const Entry& e = table_[idx];
      if (e.hash == 0) return nullptr;
      if (e.hash == h && e.key == key) return &e;
      idx = (idx + 1) & mask;
    }
  }

  const Entry* find(std::string_view key) const { return find(key, hashNonZero(key)); }

  void clear() {
    table_.clear();
    size_ = 0;
  }

  // Returns {entry_ptr, inserted}.
  std::pair<Entry*, bool> emplace(std::string_view key, uint64_t h, const ValT& val) {
    if (table_.empty()) {
      rehash(1024);
    } else if ((size_ + 1) * 10 >= table_.size() * 7) {
      rehash(table_.size() * 2);
    }
    const size_t mask = table_.size() - 1;
    size_t idx = static_cast<size_t>(h) & mask;
    while (true) {
      Entry& e = table_[idx];
      if (e.hash == 0) {
        e.hash = h;
        e.key = key;
        e.val = val;
        ++size_;
        return {&e, true};
      }
      if (e.hash == h && e.key == key) {
        return {&e, false};
      }
      idx = (idx + 1) & mask;
    }
  }

  std::pair<Entry*, bool> emplace(std::string_view key, const ValT& val) {
    return emplace(key, hashNonZero(key), val);
  }

  size_t size() const { return size_; }
  const std::vector<Entry>& buckets() const { return table_; }

  static uint64_t hashNonZero(std::string_view s) {
    uint64_t h = xxhash64(s);
    return h == 0 ? 1 : h;
  }

 private:
  void rehash(size_t new_cap) {
    std::vector<Entry> next(new_cap);
    const size_t mask = new_cap - 1;
    for (const auto& e : table_) {
      if (e.hash == 0) continue;
      size_t idx = static_cast<size_t>(e.hash) & mask;
      while (next[idx].hash != 0) idx = (idx + 1) & mask;
      next[idx] = e;
    }
    table_.swap(next);
  }

  std::vector<Entry> table_;
  size_t size_ = 0;
};

// ============================================================================
// Incremental Binary Scan Cache (LLVMSC01)
// ============================================================================

inline constexpr char kScanCacheMagic[8] = {'L', 'L', 'V', 'M', 'S', 'C', '0', '1'};
inline constexpr uint32_t kScanCacheVersion = 1;
inline constexpr uint32_t kUnitBaseFlagsMask =
    kModFlagIsThinArchive | kModFlagIsArchiveMember | kModFlagIsRustRlib;

#pragma pack(push, 1)

struct ScanCacheHeader {
  char magic[8];
  uint32_t version;
  uint32_t base_dir_str_off;
  uint64_t strtab_offset;
  uint64_t strtab_size;
  uint64_t archives_offset;
  uint32_t archive_count;
  uint32_t direct_unit_count;
  uint64_t archive_members_offset;
  uint64_t archive_member_count;
  uint64_t units_offset;
  uint32_t unit_count;
  uint32_t reserved1;
  uint64_t payload_offset;
  uint64_t payload_size;
};

struct ScanCacheArchiveEntry {
  uint32_t abs_path_str_off;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  uint64_t file_size;
  uint64_t first_member_idx;
  uint32_t member_count;
  uint32_t rmeta_skipped;
  uint8_t is_thin;
  uint8_t is_rlib;
  uint8_t reserved[6];
};

struct ScanCacheArchiveMember {
  uint32_t path_or_name_str_off;  // thin: resolved abs_path; regular: member_name
  uint32_t unit_cache_idx;        // regular: index in units[]; thin: UINT32_MAX
  uint64_t member_offset;         // 0 for thin
  uint64_t member_size;           // 0 for thin
};

struct ScanCacheUnitEntry {
  uint32_t key_str_off;           // abs_path for direct/thin-member; 0 for regular-ar member
  uint32_t module_count;
  int64_t mtime_sec;
  int64_t mtime_nsec;
  uint64_t file_size;
  uint64_t payload_offset;
};

struct ScanCacheDefRecord {
  uint32_t name_str_off;
  int32_t comdat_idx;
  uint16_t flags;
  uint8_t linkage;
  uint8_t kind;
};

struct ScanCacheUndefRecord {
  uint32_t name_str_off;
  uint8_t is_weak;
  uint8_t pad[3];
};

#pragma pack(pop)

inline bool scanRangeValid(uint64_t total_size,
                           uint64_t offset,
                           uint64_t count,
                           uint64_t elem_size) {
  if (elem_size > 0 && count > (UINT64_MAX / elem_size)) return false;
  uint64_t bytes = count * elem_size;
  if (offset > total_size) return false;
  return bytes <= total_size - offset;
}

class ScanCacheReader {
 public:
  ScanCacheReader() = default;
  ~ScanCacheReader() { close(); }

  ScanCacheReader(const ScanCacheReader&) = delete;
  ScanCacheReader& operator=(const ScanCacheReader&) = delete;

  bool open(const std::string& path, std::string_view expected_base_dir) {
    close();
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        static_cast<uint64_t>(st.st_size) < sizeof(ScanCacheHeader)) {
      ::close(fd);
      return false;
    }

    size_t sz = static_cast<size_t>(st.st_size);
    void* ptr = ::mmap(nullptr, sz, PROT_READ, MAP_PRIVATE, fd, 0);
    if (ptr == MAP_FAILED) {
      ::close(fd);
      return false;
    }

    fd_ = fd;
    data_ = static_cast<const uint8_t*>(ptr);
    size_ = sz;

    std::memcpy(&hdr_, data_, sizeof(hdr_));
    if (std::memcmp(hdr_.magic, kScanCacheMagic, sizeof(kScanCacheMagic)) != 0 ||
        hdr_.version != kScanCacheVersion ||
        !scanRangeValid(size_, hdr_.strtab_offset, hdr_.strtab_size, 1) ||
        !scanRangeValid(size_, hdr_.archives_offset, hdr_.archive_count,
                        sizeof(ScanCacheArchiveEntry)) ||
        !scanRangeValid(size_, hdr_.archive_members_offset, hdr_.archive_member_count,
                        sizeof(ScanCacheArchiveMember)) ||
        !scanRangeValid(size_, hdr_.units_offset, hdr_.unit_count,
                        sizeof(ScanCacheUnitEntry)) ||
        !scanRangeValid(size_, hdr_.payload_offset, hdr_.payload_size, 1) ||
        hdr_.strtab_size == 0 ||
        data_[hdr_.strtab_offset] != '\0' ||
        data_[hdr_.strtab_offset + hdr_.strtab_size - 1] != '\0' ||
        hdr_.base_dir_str_off >= hdr_.strtab_size) {
      close();
      return false;
    }

    if (getString(hdr_.base_dir_str_off) != expected_base_dir) {
      close();
      return false;
    }

    archive_map_.reserve(hdr_.archive_count);
    for (uint32_t i = 0; i < hdr_.archive_count; ++i) {
      ScanCacheArchiveEntry ae = getArchive(i);
      std::string_view p = getString(ae.abs_path_str_off);
      if (!p.empty()) archive_map_.emplace(p, i);
    }

    unit_map_.reserve(hdr_.unit_count);
    for (uint32_t i = 0; i < hdr_.unit_count; ++i) {
      ScanCacheUnitEntry ue = getUnit(i);
      if (ue.key_str_off == 0) continue;
      std::string_view p = getString(ue.key_str_off);
      if (!p.empty()) unit_map_.emplace(p, i);
    }

    loaded_ = true;
    return true;
  }

  void close() {
    archive_map_.clear();
    unit_map_.clear();
    if (data_ != nullptr && size_ > 0) {
      ::munmap(const_cast<uint8_t*>(data_), size_);
    }
    if (fd_ >= 0) ::close(fd_);
    data_ = nullptr;
    size_ = 0;
    fd_ = -1;
    loaded_ = false;
  }

  bool loaded() const { return loaded_; }
  uint32_t archiveCount() const { return loaded_ ? hdr_.archive_count : 0; }
  uint32_t directUnitCount() const { return loaded_ ? hdr_.direct_unit_count : 0; }
  uint32_t unitCount() const { return loaded_ ? hdr_.unit_count : 0; }
  size_t strtabSize() const { return loaded_ ? static_cast<size_t>(hdr_.strtab_size) : 0; }
  size_t payloadSize() const { return loaded_ ? static_cast<size_t>(hdr_.payload_size) : 0; }
  uint32_t baseDirStrOff() const { return loaded_ ? hdr_.base_dir_str_off : 0u; }

  std::string_view strtabSpan() const {
    if (!loaded_ || !data_) return {};
    return std::string_view(reinterpret_cast<const char*>(data_ + hdr_.strtab_offset),
                            static_cast<size_t>(hdr_.strtab_size));
  }

  bool unitPayloadSpan(uint32_t idx, const uint8_t*& ptr_out, size_t& len_out) const {
    if (!loaded_ || !data_ || idx >= hdr_.unit_count) return false;
    uint64_t start_off = getUnit(idx).payload_offset;
    uint64_t next_off =
        (idx + 1 < hdr_.unit_count) ? getUnit(idx + 1).payload_offset : hdr_.payload_size;
    if (start_off > hdr_.payload_size || next_off < start_off || next_off > hdr_.payload_size) {
      return false;
    }
    ptr_out = data_ + hdr_.payload_offset + start_off;
    len_out = static_cast<size_t>(next_off - start_off);
    return true;
  }

  std::string_view getString(uint32_t off) const {
    if (!data_ || off >= hdr_.strtab_size) return {};
    return std::string_view(reinterpret_cast<const char*>(data_ + hdr_.strtab_offset + off));
  }

  std::optional<uint32_t> findArchive(std::string_view abs_path) const {
    if (!loaded_) return std::nullopt;
    const auto* e = archive_map_.find(abs_path);
    if (!e) return std::nullopt;
    return e->val;
  }

  std::optional<uint32_t> findUnit(std::string_view abs_path) const {
    if (!loaded_) return std::nullopt;
    const auto* e = unit_map_.find(abs_path);
    if (!e) return std::nullopt;
    return e->val;
  }

  ScanCacheArchiveEntry getArchive(uint32_t idx) const {
    ScanCacheArchiveEntry ae{};
    std::memcpy(&ae,
                data_ + hdr_.archives_offset +
                    static_cast<size_t>(idx) * sizeof(ScanCacheArchiveEntry),
                sizeof(ae));
    return ae;
  }

  ScanCacheArchiveMember getArchiveMember(uint64_t idx) const {
    ScanCacheArchiveMember am{};
    std::memcpy(&am,
                data_ + hdr_.archive_members_offset +
                    static_cast<size_t>(idx) * sizeof(ScanCacheArchiveMember),
                sizeof(am));
    return am;
  }

  ScanCacheUnitEntry getUnit(uint32_t idx) const {
    ScanCacheUnitEntry ue{};
    std::memcpy(&ue,
                data_ + hdr_.units_offset +
                    static_cast<size_t>(idx) * sizeof(ScanCacheUnitEntry),
                sizeof(ue));
    return ue;
  }

  bool deserializeUnit(uint32_t idx, const ExpandedUnit& u, UnitScanOutcome& out) const {
    if (!loaded_ || idx >= hdr_.unit_count) return false;
    ScanCacheUnitEntry ue = getUnit(idx);
    if (ue.payload_offset > hdr_.payload_size) return false;

    const uint8_t* p = data_ + hdr_.payload_offset + ue.payload_offset;
    const uint8_t* end = data_ + hdr_.payload_offset + hdr_.payload_size;

    auto read_raw = [&](void* dst, size_t n) -> bool {
      if (static_cast<size_t>(end - p) < n) return false;
      std::memcpy(dst, p, n);
      p += n;
      return true;
    };

    UnitScanOutcome tmp;
    tmp.modules.reserve(ue.module_count);
    for (uint32_t m = 0; m < ue.module_count; ++m) {
      ScannedModule sm;
      uint32_t scan_flags = 0;
      uint8_t kind_u8 = 0, has_ctors_u8 = 0, prios_ext_u8 = 0, pad_u8 = 0;
      if (!read_raw(&sm.sub_module_index, sizeof(uint32_t)) ||
          !read_raw(&scan_flags, sizeof(uint32_t)) ||
          !read_raw(&kind_u8, 1) ||
          !read_raw(&has_ctors_u8, 1) ||
          !read_raw(&prios_ext_u8, 1) ||
          !read_raw(&pad_u8, 1) ||
          !read_raw(sm.sha256, 32)) {
        return false;
      }
      sm.unit_id = u.unit_id;
      sm.canonical_id = makeCanonicalId(u, sm.sub_module_index);
      sm.file_path = u.display_path;
      sm.member_name = u.member_name;
      sm.member_offset = u.member_offset;
      sm.member_size = u.member_size;
      sm.kind = static_cast<ManifestModuleKind>(kind_u8);
      sm.flags = u.base_flags | (scan_flags & ~kUnitBaseFlagsMask);
      sm.is_direct = u.is_direct;
      sm.group_id = u.group_id;
      sm.has_llvm_global_ctors = (has_ctors_u8 != 0);
      sm.ctor_prios_extracted = (prios_ext_u8 != 0);

      uint32_t comdat_count = 0;
      if (!read_raw(&comdat_count, sizeof(uint32_t))) return false;
      if (!scanRangeValid(static_cast<size_t>(end - p), 0, comdat_count, sizeof(uint32_t))) {
        return false;
      }
      sm.comdat_names.reserve(comdat_count);
      for (uint32_t c = 0; c < comdat_count; ++c) {
        uint32_t soff = 0;
        std::memcpy(&soff, p, sizeof(uint32_t));
        p += sizeof(uint32_t);
        sm.comdat_names.push_back(getString(soff));
      }

      uint32_t def_count = 0;
      if (!read_raw(&def_count, sizeof(uint32_t))) return false;
      if (!scanRangeValid(static_cast<size_t>(end - p), 0, def_count,
                          sizeof(ScanCacheDefRecord))) {
        return false;
      }
      sm.defs.reserve(def_count);
      for (uint32_t d = 0; d < def_count; ++d) {
        ScanCacheDefRecord dr{};
        std::memcpy(&dr, p, sizeof(dr));
        p += sizeof(dr);
        DefinedSym ds;
        ds.name = getString(dr.name_str_off);
        ds.name_hash = symHashNonZero(ds.name);
        ds.comdat_idx = dr.comdat_idx;
        ds.flags = dr.flags;
        ds.linkage = static_cast<LinkageKind>(dr.linkage);
        ds.kind = static_cast<SymbolKind>(dr.kind);
        sm.defs.push_back(ds);
      }

      uint32_t undef_count = 0;
      if (!read_raw(&undef_count, sizeof(uint32_t))) return false;
      if (!scanRangeValid(static_cast<size_t>(end - p), 0, undef_count,
                          sizeof(ScanCacheUndefRecord))) {
        return false;
      }
      sm.undefs.reserve(undef_count);
      for (uint32_t k = 0; k < undef_count; ++k) {
        ScanCacheUndefRecord ur{};
        std::memcpy(&ur, p, sizeof(ur));
        p += sizeof(ur);
        std::string_view uname = getString(ur.name_str_off);
        sm.undefs.push_back({uname, symHashNonZero(uname), ur.is_weak != 0});
      }

      uint32_t prio_count = 0;
      if (!read_raw(&prio_count, sizeof(uint32_t))) return false;
      if (!scanRangeValid(static_cast<size_t>(end - p), 0, prio_count, sizeof(uint32_t))) {
        return false;
      }
      sm.ctor_priorities.resize(prio_count);
      if (prio_count > 0) {
        std::memcpy(sm.ctor_priorities.data(), p, prio_count * sizeof(uint32_t));
        p += prio_count * sizeof(uint32_t);
      }

      uint32_t csec_count = 0;
      if (!read_raw(&csec_count, sizeof(uint32_t))) return false;
      if (!scanRangeValid(static_cast<size_t>(end - p), 0, csec_count, sizeof(uint32_t))) {
        return false;
      }
      sm.custom_sections_defined.reserve(csec_count);
      for (uint32_t c = 0; c < csec_count; ++c) {
        uint32_t soff = 0;
        std::memcpy(&soff, p, sizeof(uint32_t));
        p += sizeof(uint32_t);
        sm.custom_sections_defined.push_back(getString(soff));
      }

      if (sm.kind == ManifestModuleKind::NativeElf) {
        tmp.native_elf_objects++;
      } else {
        tmp.bitcode_modules++;
        if (sm.flags & kModFlagIsSplitLtoUnit) tmp.split_lto_submodules++;
      }
      tmp.modules.push_back(std::move(sm));
    }

    tmp.cache_hit = true;
    tmp.prev_cache_unit_idx = idx;
    tmp.has_stat = true;
    tmp.mtime_sec = ue.mtime_sec;
    tmp.mtime_nsec = ue.mtime_nsec;
    tmp.file_size = ue.file_size;
    out = std::move(tmp);
    return true;
  }

 private:
  int fd_ = -1;
  const uint8_t* data_ = nullptr;
  size_t size_ = 0;
  ScanCacheHeader hdr_{};
  bool loaded_ = false;
  FlatSvMap<uint32_t> archive_map_;
  FlatSvMap<uint32_t> unit_map_;
};

struct ArchiveCacheBuildInfo {
  std::string abs_path;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  uint64_t file_size = 0;
  bool is_thin = false;
  bool is_rlib = false;
  uint32_t rmeta_skipped = 0;
  struct MemberRef {
    std::string path_or_name;
    uint64_t member_offset = 0;
    uint64_t member_size = 0;
    uint32_t unit_idx = UINT32_MAX;  // Index into units[] (for regular archives)
  };
  std::vector<MemberRef> members;
};

bool writeScanCache(const std::string& cache_path,
                    const std::string& base_dir,
                    const std::vector<ArchiveCacheBuildInfo>& archives,
                    const std::vector<ExpandedUnit>& units,
                    const std::vector<UnitScanOutcome>& outcomes,
                    const std::vector<uint8_t>& unit_ctor_mutated,
                    const std::vector<ScannedModule>& all_modules,
                    const std::vector<std::vector<uint32_t>>& unit_to_modules,
                    uint64_t cache_misses,
                    const ScanCacheReader* prev_cache) {
  const bool raw_slice = prev_cache && prev_cache->loaded() &&
                         (cache_misses * 5 < units.size()) &&
                         prev_cache->strtabSize() < (512ULL << 20);
  StringPool sp;
  FlatSvMap<uint32_t> overlay_str_map;
  bool strtab_overflow = false;
  uint32_t base_dir_off = 0;
  if (raw_slice) {
    sp.reserveBytes(prev_cache->strtabSize() + 1024 * 64);
    sp.seedFromRaw(prev_cache->strtabSpan());
    overlay_str_map.reserve(std::max<size_t>(1024, cache_misses * 32 + archives.size() * 4));
    base_dir_off = prev_cache->baseDirStrOff();
  } else {
    if (prev_cache && prev_cache->loaded()) {
      sp.reserveBytes(prev_cache->strtabSize() + 1024 * 64);
    }
    sp.reserveStrings(std::max<size_t>(4096, units.size() * 8));
    base_dir_off = sp.intern(base_dir);
  }

  auto intern_str = [&](std::string_view s, uint64_t precomputed_hash = 0) -> uint32_t {
    if (!raw_slice) return sp.intern(s, precomputed_hash);
    if (s.empty()) return 0u;
    const uint64_t h = precomputed_hash ? precomputed_hash : FlatSvMap<uint32_t>::hashNonZero(s);
    if (auto* e = overlay_str_map.find(s, h)) return e->val;
    if (sp.data().size() + s.size() + 1 > UINT32_MAX) {
      strtab_overflow = true;
      return 0u;
    }
    uint32_t off = sp.appendUnique(s);
    overlay_str_map.emplace(s, h, off);
    return off;
  };

  std::vector<ScanCacheUnitEntry> unit_entries;
  unit_entries.reserve(units.size());
  std::vector<uint32_t> expanded_to_cache_unit(units.size(), UINT32_MAX);
  std::unordered_set<std::string_view> seen_unit_keys;
  seen_unit_keys.reserve(units.size() * 2 + 16);

  std::vector<uint8_t> payload;
  if (prev_cache && prev_cache->loaded()) {
    payload.reserve(prev_cache->payloadSize() + 1024 * 64);
  } else {
    payload.reserve(units.size() * 256);
  }

  auto append_raw = [&](const void* src, size_t n) {
    if (n == 0) return;
    const size_t off = payload.size();
    payload.resize(off + n);
    std::memcpy(payload.data() + off, src, n);
  };

  for (size_t i = 0; i < units.size(); ++i) {
    const ExpandedUnit& u = units[i];
    const UnitScanOutcome& oc = outcomes[i];
    if (!oc.has_stat) continue;

    const bool is_reg_ar_member = (u.base_flags & kModFlagIsArchiveMember) != 0;
    uint32_t key_off = 0;
    if (!is_reg_ar_member) {
      if (!seen_unit_keys.insert(u.abs_path).second) {
        continue;
      }
    }

    const uint8_t* raw_slice_ptr = nullptr;
    size_t raw_slice_len = 0;
    const bool copy_unchanged =
        raw_slice && oc.cache_hit && (i >= unit_ctor_mutated.size() || !unit_ctor_mutated[i]) &&
        oc.prev_cache_unit_idx != UINT32_MAX &&
        prev_cache->unitPayloadSpan(oc.prev_cache_unit_idx, raw_slice_ptr, raw_slice_len);

    if (!is_reg_ar_member) {
      if (copy_unchanged) {
        key_off = prev_cache->getUnit(oc.prev_cache_unit_idx).key_str_off;
        if (key_off == 0) key_off = intern_str(u.abs_path);
      } else {
        key_off = intern_str(u.abs_path);
      }
    }

    ScanCacheUnitEntry ue{};
    ue.key_str_off = key_off;
    ue.mtime_sec = oc.mtime_sec;
    ue.mtime_nsec = oc.mtime_nsec;
    ue.file_size = oc.file_size;
    ue.payload_offset = payload.size();
    ue.module_count = static_cast<uint32_t>(unit_to_modules[i].size());

    if (copy_unchanged) {
      append_raw(raw_slice_ptr, raw_slice_len);
    } else {
      for (uint32_t midx : unit_to_modules[i]) {
        const ScannedModule& sm = all_modules[midx];
        uint32_t scan_flags = sm.flags & ~kUnitBaseFlagsMask;
        uint8_t kind_u8 = static_cast<uint8_t>(sm.kind);
        uint8_t has_ctors_u8 = sm.has_llvm_global_ctors ? 1u : 0u;
        uint8_t prios_ext_u8 = sm.ctor_prios_extracted ? 1u : 0u;
        uint8_t pad_u8 = 0u;
        append_raw(&sm.sub_module_index, sizeof(uint32_t));
        append_raw(&scan_flags, sizeof(uint32_t));
        append_raw(&kind_u8, 1);
        append_raw(&has_ctors_u8, 1);
        append_raw(&prios_ext_u8, 1);
        append_raw(&pad_u8, 1);
        append_raw(sm.sha256, 32);

        uint32_t comdat_count = static_cast<uint32_t>(sm.comdat_names.size());
        append_raw(&comdat_count, sizeof(uint32_t));
        for (const auto& c : sm.comdat_names) {
          uint32_t soff = intern_str(c);
          append_raw(&soff, sizeof(uint32_t));
        }

        uint32_t def_count = static_cast<uint32_t>(sm.defs.size());
        append_raw(&def_count, sizeof(uint32_t));
        for (const auto& d : sm.defs) {
          ScanCacheDefRecord dr{};
          dr.name_str_off = intern_str(d.name, d.name_hash);
          dr.comdat_idx = d.comdat_idx;
          dr.flags = d.flags;
          dr.linkage = static_cast<uint8_t>(d.linkage);
          dr.kind = static_cast<uint8_t>(d.kind);
          append_raw(&dr, sizeof(dr));
        }

        uint32_t undef_count = static_cast<uint32_t>(sm.undefs.size());
        append_raw(&undef_count, sizeof(uint32_t));
        for (const auto& ud : sm.undefs) {
          ScanCacheUndefRecord ur{};
          ur.name_str_off = intern_str(ud.name, ud.name_hash);
          ur.is_weak = ud.is_weak ? 1u : 0u;
          append_raw(&ur, sizeof(ur));
        }

        uint32_t prio_count = static_cast<uint32_t>(sm.ctor_priorities.size());
        append_raw(&prio_count, sizeof(uint32_t));
        if (prio_count > 0) {
          append_raw(sm.ctor_priorities.data(), prio_count * sizeof(uint32_t));
        }

        uint32_t csec_count = static_cast<uint32_t>(sm.custom_sections_defined.size());
        append_raw(&csec_count, sizeof(uint32_t));
        for (const auto& cs : sm.custom_sections_defined) {
          uint32_t soff = intern_str(cs);
          append_raw(&soff, sizeof(uint32_t));
        }
      }
    }

    if (strtab_overflow) {
      return writeScanCache(cache_path, base_dir, archives, units, outcomes, unit_ctor_mutated,
                            all_modules, unit_to_modules, cache_misses, nullptr);
    }
    expanded_to_cache_unit[i] = static_cast<uint32_t>(unit_entries.size());
    unit_entries.push_back(ue);
  }

  std::vector<ScanCacheArchiveEntry> archive_entries;
  std::vector<ScanCacheArchiveMember> archive_members;
  archive_entries.reserve(archives.size());
  std::unordered_set<std::string_view> seen_archives;
  seen_archives.reserve(archives.size() * 2 + 16);

  for (const auto& ar : archives) {
    if (!seen_archives.insert(ar.abs_path).second) continue;
    ScanCacheArchiveEntry ae{};
    ae.abs_path_str_off = intern_str(ar.abs_path);
    ae.mtime_sec = ar.mtime_sec;
    ae.mtime_nsec = ar.mtime_nsec;
    ae.file_size = ar.file_size;
    ae.first_member_idx = archive_members.size();
    ae.member_count = static_cast<uint32_t>(ar.members.size());
    ae.rmeta_skipped = ar.rmeta_skipped;
    ae.is_thin = ar.is_thin ? 1u : 0u;
    ae.is_rlib = ar.is_rlib ? 1u : 0u;

    for (const auto& m : ar.members) {
      ScanCacheArchiveMember am{};
      am.path_or_name_str_off = intern_str(m.path_or_name);
      am.unit_cache_idx =
          (!ar.is_thin && m.unit_idx < expanded_to_cache_unit.size())
              ? expanded_to_cache_unit[m.unit_idx]
              : UINT32_MAX;
      am.member_offset = m.member_offset;
      am.member_size = m.member_size;
      archive_members.push_back(am);
    }
    if (strtab_overflow) {
      return writeScanCache(cache_path, base_dir, archives, units, outcomes, unit_ctor_mutated,
                            all_modules, unit_to_modules, cache_misses, nullptr);
    }
    archive_entries.push_back(ae);
  }

  ScanCacheHeader hdr{};
  std::memcpy(hdr.magic, kScanCacheMagic, sizeof(kScanCacheMagic));
  hdr.version = kScanCacheVersion;
  hdr.base_dir_str_off = base_dir_off;

  uint64_t off = alignUp64(sizeof(ScanCacheHeader), 8);
  hdr.archives_offset = off;
  hdr.archive_count = static_cast<uint32_t>(archive_entries.size());
  uint32_t direct_count = 0;
  for (const auto& u : units) {
    if ((u.base_flags & (kModFlagIsArchiveMember | kModFlagIsThinArchive)) == 0) {
      ++direct_count;
    }
  }
  hdr.direct_unit_count = direct_count;
  off = alignUp64(off + archive_entries.size() * sizeof(ScanCacheArchiveEntry), 8);

  hdr.archive_members_offset = off;
  hdr.archive_member_count = archive_members.size();
  off = alignUp64(off + archive_members.size() * sizeof(ScanCacheArchiveMember), 8);

  hdr.units_offset = off;
  hdr.unit_count = static_cast<uint32_t>(unit_entries.size());
  off = alignUp64(off + unit_entries.size() * sizeof(ScanCacheUnitEntry), 8);

  hdr.payload_offset = off;
  hdr.payload_size = payload.size();
  off = alignUp64(off + payload.size(), 8);

  hdr.strtab_offset = off;
  hdr.strtab_size = sp.data().size();

  fs::path cpath(cache_path);
  if (cpath.has_parent_path()) {
    std::error_code ec;
    fs::create_directories(cpath.parent_path(), ec);
  }
  std::string tmp_path =
      cache_path + ".tmp." + std::to_string(static_cast<long>(::getpid()));

  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) return false;
    uint64_t written = 0;
    auto pad_to = [&](uint64_t target) {
      static const char zeros[8] = {};
      if (target > written) {
        uint64_t diff = target - written;
        while (diff > 0) {
          uint64_t chunk = std::min<uint64_t>(diff, sizeof(zeros));
          ofs.write(zeros, static_cast<std::streamsize>(chunk));
          written += chunk;
          diff -= chunk;
        }
      }
    };
    auto write_bytes = [&](const void* ptr, size_t n) {
      if (n == 0) return;
      ofs.write(static_cast<const char*>(ptr), static_cast<std::streamsize>(n));
      written += n;
    };

    write_bytes(&hdr, sizeof(hdr));
    pad_to(hdr.archives_offset);
    write_bytes(archive_entries.data(), archive_entries.size() * sizeof(ScanCacheArchiveEntry));
    pad_to(hdr.archive_members_offset);
    write_bytes(archive_members.data(), archive_members.size() * sizeof(ScanCacheArchiveMember));
    pad_to(hdr.units_offset);
    write_bytes(unit_entries.data(), unit_entries.size() * sizeof(ScanCacheUnitEntry));
    pad_to(hdr.payload_offset);
    write_bytes(payload.data(), payload.size());
    pad_to(hdr.strtab_offset);
    write_bytes(sp.data().data(), sp.data().size());

    ofs.flush();
    if (!ofs) {
      ofs.close();
      std::error_code ec;
      fs::remove(tmp_path, ec);
      return false;
    }
  }

  std::error_code ec;
  fs::rename(tmp_path, cache_path, ec);
  if (ec) {
    std::error_code rm_ec;
    fs::remove(tmp_path, rm_ec);
    return false;
  }
  return true;
}

}  // namespace

// ============================================================================
// ManifestIndexer Implementation
// ============================================================================

ManifestIndexer::ManifestIndexer(IndexOptions opts) : opts_(std::move(opts)) {}
ManifestIndexer::~ManifestIndexer() = default;

void ManifestIndexer::addInput(LinkerInputItem item) {
  inputs_.push_back(std::move(item));
}

void ManifestIndexer::addExternalLib(std::string lib) {
  if (lib.empty()) return;
  if (std::find(external_libs_.begin(), external_libs_.end(), lib) == external_libs_.end()) {
    external_libs_.push_back(std::move(lib));
  }
}

void ManifestIndexer::addLibSearchPath(std::string dir) {
  if (dir.empty()) return;
  if (std::find(lib_search_paths_.begin(), lib_search_paths_.end(), dir) ==
      lib_search_paths_.end()) {
    lib_search_paths_.push_back(std::move(dir));
  }
}

void ManifestIndexer::addRPath(std::string rpath) {
  if (rpath.empty()) return;
  if (std::find(rpaths_.begin(), rpaths_.end(), rpath) == rpaths_.end()) {
    rpaths_.push_back(std::move(rpath));
  }
}

Error ManifestIndexer::parseResponseFile(const std::string& rsp_path,
                                         const std::string& working_dir) {
  std::string resolved = util::resolvePath(working_dir, rsp_path);
  auto text_res = util::readFileToString(resolved);
  if (!text_res) return text_res.error();
  auto tokens = util::tokenizeShellArgs(text_res.value());
  return parseLinkerArgs(tokens, working_dir);
}

Error ManifestIndexer::parseLinkerArgs(const std::vector<std::string>& args,
                                       const std::string& working_dir) {
  bool in_start_lib = false;
  bool in_whole_archive = false;
  uint32_t cur_group_id = 0;
  uint32_t next_group_id = 1;

  auto handle_ld_flag = [&](const std::string& flag,
                            const std::vector<std::string>& seq,
                            size_t& idx) {
    if (flag == "--start-lib") {
      in_start_lib = true;
    } else if (flag == "--end-lib") {
      in_start_lib = false;
    } else if (flag == "--start-group" || flag == "-(") {
      cur_group_id = next_group_id++;
    } else if (flag == "--end-group" || flag == "-)") {
      cur_group_id = 0;
    } else if (flag == "--whole-archive") {
      in_whole_archive = true;
    } else if (flag == "--no-whole-archive") {
      in_whole_archive = false;
    } else if (util::startsWith(flag, "-rpath=")) {
      addRPath(flag.substr(7));
    } else if (util::startsWith(flag, "--rpath=")) {
      addRPath(flag.substr(8));
    } else if ((flag == "-rpath" || flag == "--rpath" || flag == "-R") && idx + 1 < seq.size()) {
      addRPath(seq[++idx]);
    } else if (util::startsWith(flag, "-L")) {
      if (flag.size() > 2) addLibSearchPath(flag.substr(2));
      else if (idx + 1 < seq.size()) addLibSearchPath(seq[++idx]);
    } else if (util::startsWith(flag, "-l")) {
      std::string lib = (flag.size() > 2) ? flag.substr(2)
                                          : (idx + 1 < seq.size() ? seq[++idx] : std::string{});
      if (util::startsWith(lib, ":")) lib.erase(0, 1);
      addExternalLib(std::move(lib));
    } else if (util::startsWith(flag, "--undefined=")) {
      forced_undefined_syms_.push_back(flag.substr(12));
    } else if ((flag == "-u" || flag == "--undefined") && idx + 1 < seq.size()) {
      forced_undefined_syms_.push_back(seq[++idx]);
    } else if (util::startsWith(flag, "-u") && flag.size() > 2) {
      forced_undefined_syms_.push_back(flag.substr(2));
    } else if (util::startsWith(flag, "--entry=")) {
      opts_.entry_symbol = flag.substr(8);
    } else if ((flag == "-e" || flag == "--entry") && idx + 1 < seq.size()) {
      opts_.entry_symbol = seq[++idx];
    }
  };

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& tok = args[i];
    if (tok.empty()) continue;

    if (tok[0] == '@' && tok.size() > 1) {
      if (auto err = parseResponseFile(tok.substr(1), working_dir); err) {
        return err;
      }
      continue;
    }

    if (util::startsWith(tok, "-Wl,")) {
      auto wl_parts = util::splitChar(std::string_view(tok).substr(4), ',');
      for (size_t j = 0; j < wl_parts.size(); ++j) {
        handle_ld_flag(wl_parts[j], wl_parts, j);
      }
      continue;
    }

    if (tok[0] == '-') {
      // Skip options that consume the next argument as a non-input value.
      if (tok == "-o" || tok == "-framework" || tok == "-Xlinker" ||
          tok == "-mllvm" || tok == "-target" || tok == "-isystem") {
        if (tok == "-Xlinker" && i + 1 < args.size()) {
          ++i;
          handle_ld_flag(args[i], args, i);
        } else if (i + 1 < args.size()) {
          ++i;
        }
        continue;
      }
      handle_ld_flag(tok, args, i);
      continue;
    }

    // Positional file argument.
    std::string path = tok;
    if (isSharedLibPath(path)) {
      addExternalLib(path);
    } else if (isArchivePath(path)) {
      LinkerInputItem item;
      item.path = std::move(path);
      item.is_lazy_lib = !in_whole_archive;
      item.is_whole_archive = in_whole_archive;
      item.group_id = cur_group_id;
      addInput(std::move(item));
    } else if (util::endsWith(path, ".o") || util::endsWith(path, ".bc") ||
               util::endsWith(path, ".ll") || util::endsWith(path, ".obj") ||
               util::endsWith(path, ".lo")) {
      LinkerInputItem item;
      item.path = std::move(path);
      item.is_lazy_lib = in_start_lib;
      item.is_whole_archive = false;
      item.group_id = cur_group_id;
      addInput(std::move(item));
    }
  }
  return Error::success();
}

Error ManifestIndexer::parseNinjaTarget(const std::string& ninja_out_dir,
                                        const std::string& target_name) {
  std::error_code ec;
  fs::path out_dir_fs = fs::weakly_canonical(fs::path(ninja_out_dir), ec);
  std::string out_dir = ec ? util::normalizePath(ninja_out_dir) : out_dir_fs.generic_string();
  if (!fs::exists(fs::path(out_dir) / "build.ninja")) {
    return Error::make(ErrorCode::NotFound,
                       "build.ninja not found in '" + out_dir + "'");
  }
  opts_.base_dir = out_dir;

  // Normalize requested target into candidate forms.
  std::string clean_target = target_name;
  if (util::startsWith(clean_target, "//")) clean_target.erase(0, 2);

  std::unordered_set<std::string> candidates;
  auto add_candidate = [&](const std::string& c) {
    if (c.empty()) return;
    candidates.insert(c);
    std::string norm = util::normalizePath(c);
    candidates.insert(norm);
    if (!util::startsWith(c, "./") && c.find('/') == std::string::npos &&
        c.find(':') == std::string::npos) {
      candidates.insert("./" + c);
    }
  };
  add_candidate(clean_target);

  // Step 1: Parse build.ninja and top-level toolchain.ninja (fast, avoids scanning obj/ yet).
  NinjaFileScanResult top_scan;
  if (auto err = parseNinjaFile(out_dir + "/build.ninja", nullptr, true, true, top_scan); err) {
    return err;
  }

  std::vector<std::string> obj_subninjas;
  std::vector<std::string> other_subninjas;
  for (const auto& sub : top_scan.subninjas) {
    if (sub == "toolchain.ninja") {
      NinjaFileScanResult tc_scan;
      if (auto err = parseNinjaFile(out_dir + "/" + sub, nullptr, true, true, tc_scan); err) {
        return err;
      }
      for (auto& kv : tc_scan.phony_edges) {
        top_scan.phony_edges[kv.first] = std::move(kv.second);
      }
      for (auto& e : tc_scan.link_edges) {
        top_scan.link_edges.push_back(std::move(e));
      }
      for (auto& s : tc_scan.subninjas) {
        obj_subninjas.push_back(std::move(s));
      }
    } else if (util::startsWith(sub, "obj/")) {
      obj_subninjas.push_back(sub);
    } else {
      other_subninjas.push_back(sub);
    }
  }

  // Expand phony alias chains from `candidates` (e.g. chrome:chrome -> phony/chrome/chrome -> ./chrome).
  auto expand_phonies = [&]() {
    std::deque<std::string> q(candidates.begin(), candidates.end());
    while (!q.empty()) {
      std::string cur = std::move(q.front());
      q.pop_front();
      auto it = top_scan.phony_edges.find(cur);
      if (it == top_scan.phony_edges.end()) continue;
      for (const auto& dep : it->second) {
        if (candidates.insert(dep).second) {
          q.push_back(dep);
          std::string norm = util::normalizePath(dep);
          if (candidates.insert(norm).second) q.push_back(norm);
        }
      }
    }
  };
  expand_phonies();

  // Check if link edge was already found in build.ninja / toolchain.ninja.
  std::optional<NinjaLinkEdge> found_edge;
  for (const auto& e : top_scan.link_edges) {
    if (candidates.count(e.output) > 0 || candidates.count(util::normalizePath(e.output)) > 0) {
      found_edge = e;
      break;
    }
  }

  // Step 2: Fast heuristic check on subninja filenames matching target basenames.
  if (!found_edge && !obj_subninjas.empty()) {
    std::unordered_set<std::string> basenames;
    for (const auto& c : candidates) {
      std::string_view b = util::baseName(c);
      if (!b.empty()) {
        basenames.emplace(b);
        size_t colon = b.find(':');
        if (colon != std::string_view::npos && colon + 1 < b.size()) {
          basenames.emplace(b.substr(colon + 1));
        }
      }
    }

    std::vector<std::string> priority_subninjas;
    std::vector<std::string> remaining_subninjas;
    priority_subninjas.reserve(32);
    remaining_subninjas.reserve(obj_subninjas.size());

    for (const auto& sub : obj_subninjas) {
      std::string_view fname = util::baseName(sub);
      if (util::endsWith(fname, ".ninja")) fname.remove_suffix(6);
      bool likely = (basenames.count(std::string(fname)) > 0);
      if (!likely) {
        for (const auto& bn : basenames) {
          if (util::startsWith(fname, bn + "_")) {
            likely = true;
            break;
          }
        }
      }
      if (likely) priority_subninjas.push_back(sub);
      else remaining_subninjas.push_back(sub);
    }

    auto try_parse_subninja = [&](const std::string& sub) -> std::optional<NinjaLinkEdge> {
      NinjaFileScanResult sr;
      if (parseNinjaFile(out_dir + "/" + sub, &candidates, false, false, sr)) {
        return std::nullopt;
      }
      if (!sr.link_edges.empty()) return std::move(sr.link_edges.front());
      return std::nullopt;
    };

    for (const auto& sub : priority_subninjas) {
      if (auto edge = try_parse_subninja(sub)) {
        found_edge = std::move(edge);
        break;
      }
    }

    // Step 3: Parallel scan across all remaining subninja files if heuristic didn't match.
    if (!found_edge && !remaining_subninjas.empty()) {
      std::vector<std::string> needles;
      for (const auto& c : candidates) {
        if (c.find("phony/") == 0) continue;
        needles.push_back("build " + c + ":");
        if (!util::startsWith(c, "./") && c.find('/') == std::string::npos) {
          needles.push_back("build ./" + c + ":");
        }
      }

      const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
      const uint32_t nthreads = opts_.threads ? opts_.threads : hw;
      std::atomic<size_t> next_idx{0};
      std::atomic<bool> stop{false};
      std::mutex found_mu;

      std::vector<std::thread> workers;
      workers.reserve(nthreads);
      for (uint32_t t = 0; t < nthreads; ++t) {
        workers.emplace_back([&]() {
          while (!stop.load(std::memory_order_relaxed)) {
            size_t i = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (i >= remaining_subninjas.size()) break;
            std::string full = out_dir + "/" + remaining_subninjas[i];
            if (!fileMightDefineTarget(full, needles)) continue;
            if (auto edge = try_parse_subninja(remaining_subninjas[i])) {
              std::lock_guard<std::mutex> lock(found_mu);
              if (!found_edge) {
                found_edge = std::move(edge);
                stop.store(true, std::memory_order_relaxed);
              }
              break;
            }
          }
        });
      }
      for (auto& w : workers) w.join();
    }
  }

  // Fallback: check other top-level subninjas if still not found.
  if (!found_edge) {
    for (const auto& sub : other_subninjas) {
      NinjaFileScanResult sr;
      if (!parseNinjaFile(out_dir + "/" + sub, &candidates, false, false, sr) &&
          !sr.link_edges.empty()) {
        found_edge = std::move(sr.link_edges.front());
        break;
      }
    }
  }

  if (!found_edge) {
    return Error::make(ErrorCode::NotFound,
                       "Could not locate Ninja link edge for target '" + target_name +
                           "' in '" + out_dir + "'");
  }

  LLVMVM_LOG_INFO("index", "Found Ninja link edge '" << found_edge->output << "' (rule "
                                                     << found_edge->rule << ", "
                                                     << found_edge->explicit_inputs.size()
                                                     << " explicit inputs)");

  // Chromium's `rule link` wraps `${in}` in `-Wl,--start-group @"${rsp}" -Wl,--end-group`,
  // followed by `${solibs}`, `${libs}`, and `-Wl,--start-group ${rlibs} -Wl,--end-group`.
  constexpr uint32_t kInGroupId = 1;
  constexpr uint32_t kLibsGroupId = 2;
  constexpr uint32_t kRlibsGroupId = 3;

  // 1. Explicit inputs (${in})
  for (const auto& inp : found_edge->explicit_inputs) {
    if (inp.empty()) continue;
    if (isSharedLibPath(inp)) {
      addExternalLib(inp);
    } else if (isArchivePath(inp)) {
      addInput({inp, /*is_lazy_lib=*/true, /*is_whole_archive=*/false, kInGroupId});
    } else {
      addInput({inp, /*is_lazy_lib=*/false, /*is_whole_archive=*/false, kInGroupId});
    }
  }

  // 2. ldflags (extract -rpath, -L, -l, -u, -e; ignore compiler-only flags)
  if (auto it = found_edge->bindings.find("ldflags"); it != found_edge->bindings.end()) {
    auto tokens = util::tokenizeShellArgs(it->second);
    if (auto err = parseLinkerArgs(tokens, out_dir); err) {
      return err;
    }
  }

  // 3. solibs (explicit local shared libraries like ./libmalloc_wrapper.so)
  if (auto it = found_edge->bindings.find("solibs"); it != found_edge->bindings.end()) {
    for (const auto& tok : util::tokenizeShellArgs(it->second)) {
      if (!tok.empty()) addExternalLib(tok);
    }
  }

  // 4. libs (CRITICAL: Chromium puts libclang_rt.builtins.a as the first token of ${libs}!)
  if (auto it = found_edge->bindings.find("libs"); it != found_edge->bindings.end()) {
    std::vector<std::string> lib_flags;
    for (const auto& tok : util::tokenizeShellArgs(it->second)) {
      if (tok.empty()) continue;
      if (isArchivePath(tok)) {
        addInput({tok, /*is_lazy_lib=*/true, /*is_whole_archive=*/false, kLibsGroupId});
      } else if (isSharedLibPath(tok)) {
        addExternalLib(tok);
      } else {
        lib_flags.push_back(tok);
      }
    }
    if (!lib_flags.empty()) {
      if (auto err = parseLinkerArgs(lib_flags, out_dir); err) {
        return err;
      }
    }
  }

  // 5. rlibs (Rust .rlib archives wrapped in --start-group ... --end-group)
  if (auto it = found_edge->bindings.find("rlibs"); it != found_edge->bindings.end()) {
    for (const auto& tok : util::tokenizeShellArgs(it->second)) {
      if (tok.empty()) continue;
      addInput({tok, /*is_lazy_lib=*/true, /*is_whole_archive=*/false, kRlibsGroupId});
    }
  }

  // Preserve non-sysroot -L paths as fallback rpaths after explicit -rpath entries.
  for (const auto& dir : lib_search_paths_) {
    if (dir.find("sysroot") == std::string::npos) {
      addRPath(dir);
    }
  }

  return Error::success();
}

Result<IndexStats> ManifestIndexer::buildManifest() {
  using Clock = std::chrono::steady_clock;
  const auto t_start = Clock::now();

  if (opts_.output_manifest_path.empty()) {
    return Error::make(ErrorCode::InvalidArgument, "output_manifest_path is required");
  }
  if (inputs_.empty()) {
    return Error::make(ErrorCode::InvalidArgument, "No inputs provided to ManifestIndexer");
  }

  ensureLLVMTargetsInitialized();

  std::string base_dir = opts_.base_dir;
  if (base_dir.empty()) {
    std::error_code ec;
    base_dir = fs::current_path(ec).generic_string();
  } else {
    std::error_code ec;
    auto canon = fs::weakly_canonical(fs::path(base_dir), ec);
    base_dir = ec ? util::normalizePath(base_dir) : canon.generic_string();
  }

  IndexStats stats{};
  stats.total_input_files = inputs_.size();

  const bool use_scan_cache = opts_.incremental && !opts_.no_cache;
  const std::string scan_cache_path =
      opts_.scan_cache_path.empty() ? (opts_.output_manifest_path + ".scancache")
                                    : opts_.scan_cache_path;
  ScanCacheReader scan_cache;
  if (use_scan_cache) {
    if (scan_cache.open(scan_cache_path, base_dir)) {
      LLVMVM_LOG_INFO("index", "Loaded scan cache '" << scan_cache_path << "' ("
                                                     << scan_cache.archiveCount() << " archives, "
                                                     << scan_cache.unitCount() << " units)");
    } else {
      LLVMVM_LOG_INFO("index", "Scan cache unavailable or stale at '" << scan_cache_path
                                                                      << "'; performing full scan");
    }
  }
  bool archive_dirty = false;
  std::atomic<bool> ctor_prios_updated{false};
  std::atomic<uint64_t> cache_hits{0};
  std::atomic<uint64_t> cache_misses{0};

  // ==========================================================================
  // Phase 1: Expand direct objects, GNU thin archives (no symtab!), regular .a,
  // and Rust .rlib archives (skipping lib.rmeta / *.rmeta by filename!).
  // ==========================================================================
  std::vector<ExpandedUnit> units;
  units.reserve(inputs_.size() * 2);
  std::vector<ArchiveCacheBuildInfo> archive_records;

  // Keep mmap'd regular archive / .rlib buffers alive across Phase 2 (and ctor refinement).
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> archive_buffers;
  std::unordered_set<std::string> seen_direct_paths;

  // Pre-stat inputs in parallel (preserving exact serial error order in the expansion loop).
  struct InputStatInfo {
    std::string abs_path;
    std::string disp_path;
    struct stat st {};
    bool ok = false;
  };
  std::vector<InputStatInfo> input_stats(inputs_.size());
  if (inputs_.size() >= 64) {
    const uint32_t hw_stat = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t stat_threads = std::min<uint32_t>(
        {opts_.threads ? opts_.threads : hw_stat, 32u,
         static_cast<uint32_t>(inputs_.size())});
    std::atomic<size_t> next_inp{0};
    std::vector<std::thread> stat_workers;
    stat_workers.reserve(stat_threads);
    for (uint32_t t = 0; t < stat_threads; ++t) {
      stat_workers.emplace_back([&]() {
        while (true) {
          size_t idx = next_inp.fetch_add(1, std::memory_order_relaxed);
          if (idx >= inputs_.size()) break;
          InputStatInfo& is = input_stats[idx];
          is.abs_path = util::resolvePath(base_dir, inputs_[idx].path);
          is.disp_path = util::makeRelativeIfUnder(base_dir, is.abs_path);
          is.ok = (::stat(is.abs_path.c_str(), &is.st) == 0);
        }
      });
    }
    for (auto& w : stat_workers) w.join();
  } else {
    for (size_t idx = 0; idx < inputs_.size(); ++idx) {
      InputStatInfo& is = input_stats[idx];
      is.abs_path = util::resolvePath(base_dir, inputs_[idx].path);
      is.disp_path = util::makeRelativeIfUnder(base_dir, is.abs_path);
      is.ok = (::stat(is.abs_path.c_str(), &is.st) == 0);
    }
  }

  for (size_t inp_idx = 0; inp_idx < inputs_.size(); ++inp_idx) {
    const auto& inp = inputs_[inp_idx];
    const InputStatInfo& ist = input_stats[inp_idx];
    std::string abs_path = ist.abs_path;
    std::string disp_path = ist.disp_path;
    const bool is_rlib = isRustRlibPath(abs_path);

    if (!ist.ok) {
      return Error::make(ErrorCode::NotFound,
                         "Input file does not exist: '" + abs_path + "' (from '" + inp.path + "')");
    }
    const struct stat& st = ist.st;
    const int64_t f_mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
    const int64_t f_mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
    const uint64_t f_size = static_cast<uint64_t>(st.st_size);

    // Fast path 1a: cached archive (.a / thin .a / .rlib) with matching stat.
    if (scan_cache.loaded()) {
      if (auto ar_idx = scan_cache.findArchive(abs_path)) {
        ScanCacheArchiveEntry ae = scan_cache.getArchive(*ar_idx);
        if (ae.mtime_sec == f_mtime_sec && ae.mtime_nsec == f_mtime_nsec &&
            ae.file_size == f_size) {
          const bool ae_thin = (ae.is_thin != 0);
          const bool ae_rlib = (ae.is_rlib != 0);
          bool cache_ar_ok = true;
          if (!ae_thin) {
            for (uint32_t m = 0; m < ae.member_count; ++m) {
              ScanCacheArchiveMember am = scan_cache.getArchiveMember(ae.first_member_idx + m);
              if (am.unit_cache_idx >= scan_cache.unitCount()) {
                cache_ar_ok = false;
                break;
              }
            }
          }
          if (cache_ar_ok) {
            stats.rlib_rmeta_skipped += ae.rmeta_skipped;
            if (ae_rlib) stats.rlib_members_scanned += ae.member_count;
            else stats.archive_members_scanned += ae.member_count;

            ArchiveCacheBuildInfo arec;
            arec.abs_path = abs_path;
            arec.mtime_sec = f_mtime_sec;
            arec.mtime_nsec = f_mtime_nsec;
            arec.file_size = f_size;
            arec.is_thin = ae_thin;
            arec.is_rlib = ae_rlib;
            arec.rmeta_skipped = ae.rmeta_skipped;
            arec.members.reserve(ae.member_count);

            for (uint32_t m = 0; m < ae.member_count; ++m) {
              ScanCacheArchiveMember am = scan_cache.getArchiveMember(ae.first_member_idx + m);
              std::string_view p_or_n = scan_cache.getString(am.path_or_name_str_off);

              ExpandedUnit u;
              u.unit_id = static_cast<uint32_t>(units.size());
              u.is_direct = inp.is_whole_archive || !inp.is_lazy_lib;
              u.group_id = inp.group_id;

              if (ae_thin) {
                u.abs_path = std::string(p_or_n);
                u.display_path = util::makeRelativeIfUnder(base_dir, u.abs_path);
                u.archive_buf_idx = UINT32_MAX;
                u.base_flags = kModFlagIsThinArchive | (ae_rlib ? kModFlagIsRustRlib : 0u);
                arec.members.push_back({u.abs_path, 0, 0, UINT32_MAX});
              } else {
                u.abs_path = abs_path;
                u.display_path = disp_path;
                u.member_name = std::string(p_or_n);
                u.member_offset = am.member_offset;
                u.member_size = am.member_size;
                u.archive_buf_idx = UINT32_MAX;
                u.base_flags = kModFlagIsArchiveMember | (ae_rlib ? kModFlagIsRustRlib : 0u);
                u.has_stat = true;
                u.mtime_sec = f_mtime_sec;
                u.mtime_nsec = f_mtime_nsec;
                u.file_size = f_size;
                u.cache_unit_idx = am.unit_cache_idx;
                arec.members.push_back({u.member_name, am.member_offset, am.member_size, u.unit_id});
              }
              units.push_back(std::move(u));
            }
            if (use_scan_cache) archive_records.push_back(std::move(arec));
            continue;
          }
        }
      }

      // Fast path 1b: cached standalone non-archive file with matching stat (skip magic peek!).
      if (auto u_idx = scan_cache.findUnit(abs_path)) {
        ScanCacheUnitEntry ue = scan_cache.getUnit(*u_idx);
        if (ue.mtime_sec == f_mtime_sec && ue.mtime_nsec == f_mtime_nsec &&
            ue.file_size == f_size) {
          if (!inp.is_lazy_lib && !seen_direct_paths.insert(abs_path).second) {
            continue;
          }
          ExpandedUnit u;
          u.unit_id = static_cast<uint32_t>(units.size());
          u.display_path = std::move(disp_path);
          u.abs_path = std::move(abs_path);
          u.is_direct = !inp.is_lazy_lib;
          u.group_id = inp.group_id;
          u.base_flags = kModFlagNone;
          u.has_stat = true;
          u.mtime_sec = f_mtime_sec;
          u.mtime_nsec = f_mtime_nsec;
          u.file_size = f_size;
          u.cache_unit_idx = *u_idx;
          units.push_back(std::move(u));
          continue;
        }
      }
    }

    // Cache miss (or non-incremental): peek magic bytes (8 bytes) via POSIX open/read.
    char magic[8] = {};
    {
      int mfd = ::open(abs_path.c_str(), O_RDONLY | O_CLOEXEC);
      if (mfd < 0) {
        return Error::make(ErrorCode::IOError, "Failed to open input: " + abs_path);
      }
      ssize_t nr = ::read(mfd, magic, sizeof(magic));
      ::close(mfd);
      (void)nr;
    }

    const bool is_thin_ar = (std::memcmp(magic, llvm::object::ThinArchiveMagic, 8) == 0);
    const bool is_reg_ar = (std::memcmp(magic, llvm::object::ArchiveMagic, 8) == 0);

    if (is_thin_ar || is_reg_ar) {
      archive_dirty = true;
      auto mb_or_err = llvm::MemoryBuffer::getFile(abs_path);
      if (!mb_or_err) {
        return Error::make(ErrorCode::IOError,
                           "Failed to map archive '" + abs_path + "': " +
                               mb_or_err.getError().message());
      }
      auto ar_or_err = llvm::object::Archive::create((*mb_or_err)->getMemBufferRef());
      if (!ar_or_err) {
        return Error::make(ErrorCode::ParseError,
                           "Failed to parse archive '" + abs_path + "': " +
                               llvm::toString(ar_or_err.takeError()));
      }
      auto& ar = **ar_or_err;

      uint32_t buf_idx = UINT32_MAX;
      if (!is_thin_ar) {
        buf_idx = static_cast<uint32_t>(archive_buffers.size());
        archive_buffers.push_back(std::move(*mb_or_err));
      }

      ArchiveCacheBuildInfo arec;
      arec.abs_path = abs_path;
      arec.mtime_sec = f_mtime_sec;
      arec.mtime_nsec = f_mtime_nsec;
      arec.file_size = f_size;
      arec.is_thin = is_thin_ar;
      arec.is_rlib = is_rlib;

      const std::string ar_parent_dir = util::parentDir(abs_path);
      llvm::Error iter_err = llvm::Error::success();
      for (const auto& child : ar.children(iter_err, /*SkipInternal=*/true)) {
        auto name_or_err = child.getName();
        if (!name_or_err) {
          llvm::consumeError(name_or_err.takeError());
          continue;
        }
        std::string member_name = name_or_err->str();
        if (member_name.empty()) continue;

        // CRITICAL RUST .rlib RULE: skip lib.rmeta / *.rmeta by filename!
        // (lib.rmeta starts with \x7fELF, so inspecting its bytes would misclassify it!)
        if (is_rlib && isRmetaMemberName(member_name)) {
          stats.rlib_rmeta_skipped++;
          arec.rmeta_skipped++;
          continue;
        }

        if (is_rlib) stats.rlib_members_scanned++;
        else stats.archive_members_scanned++;

        ExpandedUnit u;
        u.unit_id = static_cast<uint32_t>(units.size());
        u.is_direct = inp.is_whole_archive || !inp.is_lazy_lib;
        u.group_id = inp.group_id;

        if (is_thin_ar) {
          // Resolve thin archive member path relative to the .a parent directory directly
          // to its underlying .o file (preserving rebuild provenance & hotswap lookup!).
          u.abs_path = util::resolvePath(ar_parent_dir, member_name);
          u.display_path = util::makeRelativeIfUnder(base_dir, u.abs_path);
          u.member_name.clear();
          u.member_offset = 0;
          u.member_size = 0;
          u.archive_buf_idx = UINT32_MAX;
          u.base_flags = kModFlagIsThinArchive | (is_rlib ? kModFlagIsRustRlib : 0u);
          arec.members.push_back({u.abs_path, 0, 0, UINT32_MAX});
        } else {
          auto size_or_err = child.getSize();
          if (!size_or_err) {
            llvm::consumeError(size_or_err.takeError());
            continue;
          }
          uint64_t msize = *size_or_err;
          if (msize == 0) continue;
          u.abs_path = abs_path;
          u.display_path = disp_path;
          u.member_name = std::move(member_name);
          u.member_offset = child.getDataOffset();
          u.member_size = msize;
          u.archive_buf_idx = buf_idx;
          u.base_flags = kModFlagIsArchiveMember | (is_rlib ? kModFlagIsRustRlib : 0u);
          u.has_stat = true;
          u.mtime_sec = f_mtime_sec;
          u.mtime_nsec = f_mtime_nsec;
          u.file_size = f_size;
          arec.members.push_back({u.member_name, u.member_offset, u.member_size, u.unit_id});
        }
        units.push_back(std::move(u));
      }
      if (iter_err) {
        return Error::make(ErrorCode::ParseError,
                           "Error iterating archive '" + abs_path + "': " +
                               llvm::toString(std::move(iter_err)));
      }
      if (use_scan_cache) archive_records.push_back(std::move(arec));
    } else {
      // Direct object / bitcode / textual IR file.
      if (!inp.is_lazy_lib && !seen_direct_paths.insert(abs_path).second) {
        continue;  // Skip exact duplicate direct object entry.
      }
      ExpandedUnit u;
      u.unit_id = static_cast<uint32_t>(units.size());
      u.display_path = std::move(disp_path);
      u.abs_path = std::move(abs_path);
      u.is_direct = !inp.is_lazy_lib;
      u.group_id = inp.group_id;
      u.base_flags = kModFlagNone;
      u.has_stat = true;
      u.mtime_sec = f_mtime_sec;
      u.mtime_nsec = f_mtime_nsec;
      u.file_size = f_size;
      units.push_back(std::move(u));
    }
  }

  const auto t_phase1 = Clock::now();
  LLVMVM_LOG_INFO("index", "Expanded " << inputs_.size() << " inputs into " << units.size()
                                       << " scannable units (skipped " << stats.rlib_rmeta_skipped
                                       << " .rmeta entries) in "
                                       << std::chrono::duration<double>(t_phase1 - t_start).count()
                                       << "s");

  // ==========================================================================
  // Phase 2: Parallel Scanning (IRSymtab / ELFObjectFile / .ll + SHA-256)
  // ==========================================================================
  std::vector<UnitScanOutcome> outcomes(units.size());
  const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
  const uint32_t num_threads = std::min<uint32_t>(
      opts_.threads ? opts_.threads : hw,
      static_cast<uint32_t>(std::max<size_t>(1, units.size())));

  std::atomic<size_t> next_unit{0};
  std::vector<std::unique_ptr<llvm::BumpPtrAllocator>> worker_allocs(num_threads);
  std::vector<std::thread> workers;
  workers.reserve(num_threads);

  for (uint32_t t = 0; t < num_threads; ++t) {
    worker_allocs[t] = std::make_unique<llvm::BumpPtrAllocator>();
    workers.emplace_back([&, t]() {
      llvm::StringSaver saver(*worker_allocs[t]);
      while (true) {
        size_t i = next_unit.fetch_add(1, std::memory_order_relaxed);
        if (i >= units.size()) break;

        const ExpandedUnit& u = units[i];
        UnitScanOutcome& out = outcomes[i];

        // Fast path 2a: Phase 1 already matched a cached direct file or regular archive member.
        if (u.cache_unit_idx != UINT32_MAX) {
          if (scan_cache.deserializeUnit(u.cache_unit_idx, u, out)) {
            cache_hits.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
        }

        // Fast path 2b: thin archive member `.o` checked against ScanCache by (abs_path, mtime, size).
        int64_t u_mtime_sec = u.mtime_sec;
        int64_t u_mtime_nsec = u.mtime_nsec;
        uint64_t u_file_size = u.file_size;
        bool u_has_stat = u.has_stat;

        if (u.archive_buf_idx == UINT32_MAX && !u_has_stat) {
          struct stat ust {};
          if (::stat(u.abs_path.c_str(), &ust) == 0) {
            u_mtime_sec = static_cast<int64_t>(ust.st_mtim.tv_sec);
            u_mtime_nsec = static_cast<int64_t>(ust.st_mtim.tv_nsec);
            u_file_size = static_cast<uint64_t>(ust.st_size);
            u_has_stat = true;
          }
        }

        if (scan_cache.loaded() && u.archive_buf_idx == UINT32_MAX && u_has_stat &&
            (u.base_flags & kModFlagIsArchiveMember) == 0) {
          if (auto u_idx = scan_cache.findUnit(u.abs_path)) {
            ScanCacheUnitEntry ue = scan_cache.getUnit(*u_idx);
            if (ue.mtime_sec == u_mtime_sec && ue.mtime_nsec == u_mtime_nsec &&
                ue.file_size == u_file_size &&
                scan_cache.deserializeUnit(*u_idx, u, out)) {
              cache_hits.fetch_add(1, std::memory_order_relaxed);
              continue;
            }
          }
        }

        cache_misses.fetch_add(1, std::memory_order_relaxed);
        out.has_stat = u_has_stat;
        out.mtime_sec = u_mtime_sec;
        out.mtime_nsec = u_mtime_nsec;
        out.file_size = u_file_size;

        std::unique_ptr<llvm::MemoryBuffer> owned_buf;
        llvm::MemoryBufferRef raw_buf;

        if (u.archive_buf_idx != UINT32_MAX) {
          const llvm::MemoryBuffer& abuf = *archive_buffers[u.archive_buf_idx];
          if (u.member_offset + u.member_size > abuf.getBufferSize()) {
            out.error_msg = "Archive member out of bounds: " + u.display_path + "(" +
                            u.member_name + ")";
            continue;
          }
          llvm::StringRef slice(abuf.getBufferStart() + u.member_offset,
                                static_cast<size_t>(u.member_size));
          raw_buf = llvm::MemoryBufferRef(slice, u.member_name);
        } else if ((u.base_flags & kModFlagIsArchiveMember) != 0 && u.member_size > 0) {
          // Rare fallback if a cached regular-archive member failed deserialization.
          auto mb_or_err = llvm::MemoryBuffer::getFileSlice(
              u.abs_path, u.member_size, u.member_offset);
          if (!mb_or_err) {
            out.error_msg = "Failed to open archive slice '" + u.abs_path + "(" +
                            u.member_name + ")': " + mb_or_err.getError().message();
            continue;
          }
          owned_buf = std::move(*mb_or_err);
          raw_buf = owned_buf->getMemBufferRef();
        } else {
          auto mb_or_err = llvm::MemoryBuffer::getFile(u.abs_path);
          if (!mb_or_err) {
            out.error_msg = "Failed to open '" + u.abs_path + "': " +
                            mb_or_err.getError().message();
            continue;
          }
          owned_buf = std::move(*mb_or_err);
          raw_buf = owned_buf->getMemBufferRef();
        }

        if (raw_buf.getBufferSize() == 0) continue;

        uint8_t digest[32];
        sha256Raw(raw_buf.getBufferStart(), raw_buf.getBufferSize(), digest);

        llvm::file_magic magic = llvm::identify_magic(raw_buf.getBuffer());
        if (magic == llvm::file_magic::bitcode) {
          scanBitcodePayload(raw_buf, u, ManifestModuleKind::Bitcode, digest, saver, out);
        } else if (magic == llvm::file_magic::elf_relocatable) {
          scanElfPayload(raw_buf, u, digest, saver, out);
        } else if (util::endsWith(u.display_path, ".ll") ||
                   util::endsWith(u.member_name, ".ll")) {
          scanTextualIRPayload(raw_buf, u, digest, saver, out);
        } else {
          // Last-chance check for textual LLVM IR without .ll extension.
          llvm::StringRef head = raw_buf.getBuffer().take_front(512);
          if (head.contains("define ") || head.contains("target triple") ||
              head.contains("source_filename")) {
            scanTextualIRPayload(raw_buf, u, digest, saver, out);
          }
        }
      }
    });
  }
  for (auto& w : workers) w.join();

  stats.cache_hits = cache_hits.load(std::memory_order_relaxed);
  stats.cache_misses = cache_misses.load(std::memory_order_relaxed);
  const auto t_phase2 = Clock::now();

  // Flatten scanned modules in strict deterministic link order and check for scan errors.
  std::vector<ScannedModule> all_modules;
  all_modules.reserve(units.size() * 2);
  std::vector<std::vector<uint32_t>> unit_to_modules(units.size());

  for (size_t i = 0; i < outcomes.size(); ++i) {
    auto& oc = outcomes[i];
    if (!oc.error_msg.empty()) {
      return Error::make(ErrorCode::IndexError,
                         "Scan failed for '" + units[i].display_path +
                             (units[i].member_name.empty() ? "" : "(" + units[i].member_name + ")") +
                             "': " + oc.error_msg);
    }
    stats.bitcode_modules += oc.bitcode_modules;
    stats.split_lto_submodules += oc.split_lto_submodules;
    stats.native_elf_objects += oc.native_elf_objects;
    for (auto& sm : oc.modules) {
      sm.raw_idx = static_cast<uint32_t>(all_modules.size());
      unit_to_modules[sm.unit_id].push_back(sm.raw_idx);
      all_modules.push_back(std::move(sm));
    }
  }

  LLVMVM_LOG_INFO("index", "Scanned " << all_modules.size() << " modules ("
                                      << stats.bitcode_modules << " bitcode, "
                                      << stats.split_lto_submodules << " split-LTO submodules, "
                                      << stats.native_elf_objects << " native ELF; cache_hits="
                                      << stats.cache_hits << " cache_misses="
                                      << stats.cache_misses << ") in "
                                      << std::chrono::duration<double>(t_phase2 - t_phase1).count()
                                      << "s");

  // ==========================================================================
  // Phase 3: Exact ld.lld-style Reachability Worklist BFS (flat hash tables)
  // ==========================================================================
  std::vector<bool> active_unit(units.size(), false);
  std::vector<bool> active_mod(all_modules.size(), false);

  if (!opts_.compute_reachability) {
    std::fill(active_unit.begin(), active_unit.end(), true);
    std::fill(active_mod.begin(), active_mod.end(), true);
  } else {
    struct ProviderNode {
      uint32_t mod_idx;
      uint32_t next;
    };
    struct ProviderHead {
      uint32_t head;
      uint32_t tail;
    };

    size_t est_lazy_defs = 0;
    size_t est_all_defs = 0;
    for (const auto& sm : all_modules) {
      est_all_defs += sm.defs.size();
      if (!(sm.is_direct && opts_.include_all_direct_objects)) {
        est_lazy_defs += sm.defs.size();
      }
    }

    std::vector<ProviderNode> provider_nodes;
    provider_nodes.reserve(est_lazy_defs + 64);
    FlatSvMap<ProviderHead> lazy_providers;
    lazy_providers.reserve(std::max<size_t>(1024, est_lazy_defs / 2));

    for (const auto& sm : all_modules) {
      if (sm.is_direct && opts_.include_all_direct_objects) continue;
      for (const auto& d : sm.defs) {
        uint32_t node_idx = static_cast<uint32_t>(provider_nodes.size());
        provider_nodes.push_back({sm.raw_idx, UINT32_MAX});
        auto [entry, inserted] =
            lazy_providers.emplace(d.name, d.name_hash, ProviderHead{node_idx, node_idx});
        if (!inserted) {
          provider_nodes[entry->val.tail].next = node_idx;
          entry->val.tail = node_idx;
        }
      }
    }

    // State: 1 = queued, 2 = defined
    FlatSvMap<uint8_t> sym_state;
    sym_state.reserve(std::max<size_t>(1024, est_all_defs / 2));
    std::vector<std::pair<std::string_view, uint64_t>> worklist;
    worklist.reserve(65536);
    size_t wl_head = 0;

    auto activate_unit = [&](uint32_t uid) {
      if (active_unit[uid]) return;
      active_unit[uid] = true;
      // Activate ALL split-LTO sibling sub-modules of this .o atomically!
      for (uint32_t midx : unit_to_modules[uid]) {
        active_mod[midx] = true;
        const ScannedModule& sm = all_modules[midx];
        for (const auto& d : sm.defs) {
          auto [e, inserted] = sym_state.emplace(d.name, d.name_hash, 2u);
          if (!inserted) e->val = 2u;
        }
        for (const auto& u : sm.undefs) {
          // Only STRONG undefined symbols trigger archive member extraction!
          if (u.is_weak) continue;
          auto [e, inserted] = sym_state.emplace(u.name, u.name_hash, 1u);
          if (inserted) {
            worklist.emplace_back(u.name, u.name_hash);
          }
        }
      }
    };

    // 1. Seed direct objects (and --whole-archive members).
    if (opts_.include_all_direct_objects) {
      for (const auto& u : units) {
        if (u.is_direct) activate_unit(u.unit_id);
      }
    }

    // 2. Seed entry symbol + explicit -u/--undefined roots.
    auto seed_root = [&](std::string_view sym) {
      if (sym.empty()) return;
      uint64_t h = FlatSvMap<uint8_t>::hashNonZero(sym);
      auto [e, inserted] = sym_state.emplace(sym, h, 1u);
      if (inserted) worklist.emplace_back(sym, h);
    };
    seed_root(opts_.entry_symbol);
    for (const auto& s : forced_undefined_syms_) {
      seed_root(s);
    }

    // 3. Worklist closure until fixed point.
    while (wl_head < worklist.size()) {
      auto [sym, h] = worklist[wl_head++];
      if (auto* st = sym_state.find(sym, h); st && st->val == 2u) continue;

      auto* pit = lazy_providers.find(sym, h);
      if (!pit) continue;

      for (uint32_t cur = pit->val.head; cur != UINT32_MAX; cur = provider_nodes[cur].next) {
        uint32_t uid = all_modules[provider_nodes[cur].mod_idx].unit_id;
        if (!active_unit[uid]) {
          activate_unit(uid);
          break;  // First provider in link order satisfies the undefined symbol.
        }
      }
    }
  }

  // Collect active modules in strict deterministic link order and assign dense ModuleIds.
  std::vector<uint32_t> active_raw_indices;
  active_raw_indices.reserve(all_modules.size());
  for (uint32_t i = 0; i < all_modules.size(); ++i) {
    if (active_mod[i]) active_raw_indices.push_back(i);
  }
  stats.active_modules = active_raw_indices.size();

  // ==========================================================================
  // Phase 4: Deterministic Final Symbol Resolution, Atomic COMDAT Selection,
  // Custom Sections, Native ELF STT_TLS Tagging, and Ctor Discovery
  // ==========================================================================
  struct WinningSymbol {
    std::string_view name;
    uint64_t name_hash = 0;
    ModuleId module_id = kInvalidModuleId;
    uint16_t flags = kSymFlagNone;
    LinkageKind linkage = LinkageKind::External;
    SymbolKind kind = SymbolKind::Unknown;
    bool is_test = false;
  };
  struct WinningComdat {
    uint32_t unit_id = 0;
    bool is_test = false;
    bool has_strong = false;
  };

  size_t est_active_defs = 0;
  size_t est_active_comdats = 0;
  std::vector<uint8_t> mod_is_test(active_raw_indices.size(), 0);
  for (size_t di = 0; di < active_raw_indices.size(); ++di) {
    const ScannedModule& sm = all_modules[active_raw_indices[di]];
    est_active_defs += sm.defs.size();
    est_active_comdats += sm.comdat_names.size();
    mod_is_test[di] =
        util::isTestRegistrationPath(sm.member_name.empty() ? sm.file_path : sm.member_name) ? 1u
                                                                                             : 0u;
  }

  // Maps COMDAT group name -> winning unit_id (shared across split-LTO sub-modules of same .o!).
  // Production (non-test) modules beat test-registration modules on weak COMDAT ties while
  // strong-vs-strong keeps strict first-seen link order.
  FlatSvMap<WinningComdat> winning_comdat_unit;
  winning_comdat_unit.reserve(std::max<size_t>(256, est_active_comdats / 2));

  // Step 4a pre-pass: determine winning unit per COMDAT group across all active modules.
  for (ModuleId dense_id = 0; dense_id < active_raw_indices.size(); ++dense_id) {
    const ScannedModule& sm = all_modules[active_raw_indices[dense_id]];
    if (sm.comdat_names.empty()) continue;
    std::vector<uint8_t> c_strong(sm.comdat_names.size(), 0);
    for (const auto& d : sm.defs) {
      if (d.comdat_idx >= 0 && static_cast<size_t>(d.comdat_idx) < c_strong.size() &&
          linkageRank(d.linkage) == 3) {
        c_strong[static_cast<size_t>(d.comdat_idx)] = 1u;
      }
    }
    const bool is_test = (mod_is_test[dense_id] != 0);
    for (size_t c = 0; c < sm.comdat_names.size(); ++c) {
      const bool has_strong = (c_strong[c] != 0);
      auto [entry, inserted] = winning_comdat_unit.emplace(
          sm.comdat_names[c], WinningComdat{sm.unit_id, is_test, has_strong});
      if (!inserted) {
        if (entry->val.unit_id == sm.unit_id) {
          entry->val.has_strong = entry->val.has_strong || has_strong;
        } else if ((has_strong && !entry->val.has_strong) ||
                   (!has_strong && !entry->val.has_strong && !is_test && entry->val.is_test)) {
          entry->val = WinningComdat{sm.unit_id, is_test, has_strong};
        }
      }
    }
  }

  FlatSvMap<WinningSymbol> resolved_syms;
  resolved_syms.reserve(std::max<size_t>(1024, est_active_defs / 2));

  std::unordered_set<std::string_view> referenced_custom_sections;
  std::vector<uint32_t> modules_needing_ctor_prio;

  for (ModuleId dense_id = 0; dense_id < active_raw_indices.size(); ++dense_id) {
    const ScannedModule& sm = all_modules[active_raw_indices[dense_id]];
    const bool is_test = (mod_is_test[dense_id] != 0);

    // Step 4a: Apply precomputed atomic COMDAT group decision (split-LTO #0 and #1 stay paired).
    std::vector<bool> comdat_kept(sm.comdat_names.size(), true);
    for (size_t c = 0; c < sm.comdat_names.size(); ++c) {
      auto* entry = winning_comdat_unit.find(sm.comdat_names[c]);
      if (entry && entry->val.unit_id != sm.unit_id) {
        comdat_kept[c] = false;
      }
    }

    // Step 4b: Strong > Weak/LinkOnceODR/WeakODR > Common; prefer non-test on non-strong ties.
    for (const auto& d : sm.defs) {
      if (d.comdat_idx >= 0 &&
          static_cast<size_t>(d.comdat_idx) < comdat_kept.size() &&
          !comdat_kept[static_cast<size_t>(d.comdat_idx)]) {
        continue;
      }
      WinningSymbol ws{d.name, d.name_hash, dense_id, d.flags, d.linkage, d.kind, is_test};
      auto [entry, inserted] = resolved_syms.emplace(d.name, d.name_hash, ws);
      if (!inserted) {
        const int r_new = linkageRank(d.linkage);
        const int r_old = linkageRank(entry->val.linkage);
        if (r_new > r_old ||
            (r_new == r_old && r_new < 3 && !is_test && entry->val.is_test)) {
          entry->val = ws;
        }
      }
    }

    // Step 4c: Detect __start_<sec> / __stop_<sec> undefined references.
    for (const auto& u : sm.undefs) {
      if (util::startsWith(u.name, "__start_") && u.name.size() > 8) {
        referenced_custom_sections.insert(u.name.substr(8));
      } else if (util::startsWith(u.name, "__stop_") && u.name.size() > 7) {
        referenced_custom_sections.insert(u.name.substr(7));
      }
    }

    if (sm.has_llvm_global_ctors && !sm.ctor_prios_extracted) {
      modules_needing_ctor_prio.push_back(dense_id);
    }
  }

  // Step 4d: Extract exact llvm.global_ctors priorities in parallel ONLY for active ctor bitcode
  // modules (via getLazyModule — never parses function bodies!).
  if (!modules_needing_ctor_prio.empty()) {
    std::atomic<size_t> next_ctor{0};
    const uint32_t ctor_threads = std::min<uint32_t>(
        num_threads, static_cast<uint32_t>(modules_needing_ctor_prio.size()));
    std::vector<std::thread> ctor_workers;
    ctor_workers.reserve(ctor_threads);

    for (uint32_t t = 0; t < ctor_threads; ++t) {
      ctor_workers.emplace_back([&]() {
        while (true) {
          size_t idx = next_ctor.fetch_add(1, std::memory_order_relaxed);
          if (idx >= modules_needing_ctor_prio.size()) break;

          ModuleId dense_id = modules_needing_ctor_prio[idx];
          ScannedModule& sm = all_modules[active_raw_indices[dense_id]];
          const ExpandedUnit& u = units[sm.unit_id];

          std::unique_ptr<llvm::MemoryBuffer> owned_buf;
          llvm::MemoryBufferRef raw_buf;
          if (u.archive_buf_idx != UINT32_MAX) {
            const llvm::MemoryBuffer& abuf = *archive_buffers[u.archive_buf_idx];
            llvm::StringRef slice(abuf.getBufferStart() + u.member_offset,
                                  static_cast<size_t>(u.member_size));
            raw_buf = llvm::MemoryBufferRef(slice, u.member_name);
          } else if ((u.base_flags & kModFlagIsArchiveMember) != 0 && u.member_size > 0) {
            auto mb_or_err = llvm::MemoryBuffer::getFileSlice(
                u.abs_path, u.member_size, u.member_offset);
            if (!mb_or_err) continue;
            owned_buf = std::move(*mb_or_err);
            raw_buf = owned_buf->getMemBufferRef();
          } else {
            auto mb_or_err = llvm::MemoryBuffer::getFile(u.abs_path);
            if (!mb_or_err) continue;
            owned_buf = std::move(*mb_or_err);
            raw_buf = owned_buf->getMemBufferRef();
          }

          llvm::MemoryBufferRef bc_buf = raw_buf;
          std::unique_ptr<llvm::object::ObjectFile> emb_obj;
          if (sm.kind == ManifestModuleKind::EmbeddedBitcode) {
            auto obj_or_err = llvm::object::ObjectFile::createELFObjectFile(raw_buf);
            if (!obj_or_err) {
              llvm::consumeError(obj_or_err.takeError());
              continue;
            }
            emb_obj = std::move(*obj_or_err);
            bool found_sec = false;
            for (const auto& sec : emb_obj->sections()) {
              auto nm = sec.getName();
              if (!nm) {
                llvm::consumeError(nm.takeError());
                continue;
              }
              if (*nm == ".llvm.lto" || *nm == ".llvmbc") {
                if (auto c = sec.getContents()) {
                  if (c->size() > 4 &&
                      llvm::identify_magic(*c) == llvm::file_magic::bitcode) {
                    bc_buf = llvm::MemoryBufferRef(*c, u.display_path);
                    found_sec = true;
                    break;
                  }
                } else {
                  llvm::consumeError(c.takeError());
                }
              }
            }
            if (!found_sec) continue;
          }

          auto prios = extractBitcodeCtorPriorities(bc_buf, sm.sub_module_index);
          sm.ctor_priorities.clear();
          for (uint32_t p : prios) {
            sm.ctor_priorities.push_back(p);
          }
          if (sm.ctor_priorities.empty()) {
            // llvm.global_ctors existed only with null/erased entries.
            sm.flags &= ~kModFlagHasCtors;
          }
          sm.ctor_prios_extracted = true;
          ctor_prios_updated.store(true, std::memory_order_relaxed);
        }
      });
    }
    for (auto& w : ctor_workers) w.join();
  }
  std::vector<uint8_t> unit_ctor_mutated(units.size(), 0);
  for (ModuleId dense_id : modules_needing_ctor_prio) {
    const ScannedModule& sm = all_modules[active_raw_indices[dense_id]];
    if (sm.ctor_prios_extracted && sm.unit_id < unit_ctor_mutated.size()) {
      unit_ctor_mutated[sm.unit_id] = 1u;
    }
  }

  // Build priority-sorted constructor table, custom section table, and native TLS symbol list.
  std::vector<ManifestCtorEntry> ctor_entries;
  std::vector<std::pair<std::string_view, ModuleId>> custom_section_entries;
  std::vector<std::string_view> native_tls_syms;

  std::unordered_set<ModuleId> ctor_module_set;
  for (ModuleId dense_id = 0; dense_id < active_raw_indices.size(); ++dense_id) {
    const ScannedModule& sm = all_modules[active_raw_indices[dense_id]];

    if (sm.flags & kModFlagHasCtors) {
      std::vector<uint32_t> prios;
      if (sm.ctor_priorities.empty()) {
        prios.push_back(65535u);
      } else {
        prios.assign(sm.ctor_priorities.begin(), sm.ctor_priorities.end());
      }
      std::sort(prios.begin(), prios.end());
      prios.erase(std::unique(prios.begin(), prios.end()), prios.end());
      for (uint32_t p : prios) {
        ManifestCtorEntry ce{};
        ce.priority = p;
        ce.link_order = dense_id;
        ce.module_id = dense_id;
        ce.reserved = 0;
        ctor_entries.push_back(ce);
      }
      ctor_module_set.insert(dense_id);
    }

    for (const auto& sec : sm.custom_sections_defined) {
      if (referenced_custom_sections.count(sec) > 0 || isValidCIdentifier(sec)) {
        custom_section_entries.emplace_back(sec, dense_id);
      }
    }
  }

  std::sort(ctor_entries.begin(), ctor_entries.end(),
            [](const ManifestCtorEntry& a, const ManifestCtorEntry& b) {
              if (a.priority != b.priority) return a.priority < b.priority;
              if (a.link_order != b.link_order) return a.link_order < b.link_order;
              return a.module_id < b.module_id;
            });

  // Collect winning symbols in deterministic order (sorted by name) and native ELF STT_TLS list.
  std::vector<WinningSymbol> sorted_syms;
  sorted_syms.reserve(resolved_syms.size());
  for (const auto& bucket : resolved_syms.buckets()) {
    if (bucket.hash == 0) continue;
    sorted_syms.push_back(bucket.val);
    if (bucket.val.flags & kSymFlagNativeTls) {
      native_tls_syms.emplace_back(bucket.val.name);
    }
  }
  if (sorted_syms.size() >= 65536 && num_threads > 1) {
    const size_t n = sorted_syms.size();
    const size_t p_cnt = std::min<size_t>(num_threads, 32u);
    constexpr size_t kSamplesPerBucket = 16;
    const size_t num_samples = p_cnt * kSamplesPerBucket;
    std::vector<std::string_view> samples(num_samples);
    for (size_t s = 0; s < num_samples; ++s) {
      samples[s] = sorted_syms[(s * n) / num_samples].name;
    }
    std::sort(samples.begin(), samples.end());
    std::vector<std::string_view> splitters(p_cnt - 1);
    for (size_t k = 0; k + 1 < p_cnt; ++k) {
      splitters[k] = samples[(k + 1) * kSamplesPerBucket];
    }

    std::vector<uint8_t> bucket_of(n);
    std::vector<std::vector<size_t>> counts(p_cnt, std::vector<size_t>(p_cnt, 0));
    {
      std::vector<std::thread> count_workers;
      count_workers.reserve(p_cnt);
      for (size_t t = 0; t < p_cnt; ++t) {
        count_workers.emplace_back([&, t]() {
          const size_t lo = (t * n) / p_cnt;
          const size_t hi = ((t + 1) * n) / p_cnt;
          auto& local_counts = counts[t];
          for (size_t i = lo; i < hi; ++i) {
            auto it = std::upper_bound(splitters.begin(), splitters.end(), sorted_syms[i].name);
            uint8_t b = static_cast<uint8_t>(it - splitters.begin());
            bucket_of[i] = b;
            ++local_counts[b];
          }
        });
      }
      for (auto& w : count_workers) w.join();
    }

    std::vector<size_t> bucket_offsets(p_cnt + 1, 0);
    std::vector<std::vector<size_t>> thread_offsets(p_cnt, std::vector<size_t>(p_cnt, 0));
    size_t pos = 0;
    for (size_t b = 0; b < p_cnt; ++b) {
      bucket_offsets[b] = pos;
      for (size_t t = 0; t < p_cnt; ++t) {
        thread_offsets[t][b] = pos;
        pos += counts[t][b];
      }
    }
    bucket_offsets[p_cnt] = pos;

    std::vector<WinningSymbol> tmp_syms(n);
    {
      std::vector<std::thread> scatter_workers;
      scatter_workers.reserve(p_cnt);
      for (size_t t = 0; t < p_cnt; ++t) {
        scatter_workers.emplace_back([&, t]() {
          const size_t lo = (t * n) / p_cnt;
          const size_t hi = ((t + 1) * n) / p_cnt;
          auto& cursors = thread_offsets[t];
          for (size_t i = lo; i < hi; ++i) {
            tmp_syms[cursors[bucket_of[i]]++] = sorted_syms[i];
          }
        });
      }
      for (auto& w : scatter_workers) w.join();
    }

    {
      std::vector<std::thread> sort_workers;
      sort_workers.reserve(p_cnt);
      for (size_t b = 0; b < p_cnt; ++b) {
        sort_workers.emplace_back([&, b]() {
          if (bucket_offsets[b + 1] - bucket_offsets[b] > 1) {
            std::sort(tmp_syms.begin() + static_cast<std::ptrdiff_t>(bucket_offsets[b]),
                      tmp_syms.begin() + static_cast<std::ptrdiff_t>(bucket_offsets[b + 1]),
                      [](const WinningSymbol& a, const WinningSymbol& c) {
                        return a.name < c.name;
                      });
          }
        });
      }
      for (auto& w : sort_workers) w.join();
    }
    sorted_syms.swap(tmp_syms);
  } else {
    std::sort(sorted_syms.begin(), sorted_syms.end(),
              [](const WinningSymbol& a, const WinningSymbol& b) { return a.name < b.name; });
  }
  std::sort(native_tls_syms.begin(), native_tls_syms.end());

  stats.defined_symbols = sorted_syms.size();
  stats.ctor_modules = ctor_module_set.size();
  stats.external_libs = external_libs_.size();
  stats.custom_section_refs = referenced_custom_sections.size();

  const auto t_phase34 = Clock::now();
  // ==========================================================================
  // Phase 5: Serialize Flat mmap-able Binary Manifest & Atomically Rename
  // ==========================================================================
  StringPool strpool;
  strpool.reserveStrings(active_raw_indices.size() * 2 + 1024);
  strpool.reserveBytes(sorted_syms.size() * 48 + active_raw_indices.size() * 128 + 4096);
  uint32_t base_dir_off = strpool.intern(base_dir);
  uint32_t entry_sym_off = strpool.intern(opts_.entry_symbol);

  std::vector<ManifestModuleEntry> mod_entries(active_raw_indices.size());
  for (ModuleId dense_id = 0; dense_id < active_raw_indices.size(); ++dense_id) {
    const ScannedModule& sm = all_modules[active_raw_indices[dense_id]];
    ManifestModuleEntry& e = mod_entries[dense_id];
    std::memset(&e, 0, sizeof(e));
    e.module_id = dense_id;
    e.canonical_id_str_off = strpool.intern(sm.canonical_id);
    e.file_path_str_off = strpool.intern(sm.file_path);
    e.member_name_str_off = strpool.intern(sm.member_name);
    e.member_offset = sm.member_offset;
    e.member_size = sm.member_size;
    e.sub_module_index = sm.sub_module_index;
    e.kind = static_cast<uint8_t>(sm.kind);
    e.flags = sm.flags;
    e.link_order = dense_id;
    std::memcpy(e.content_sha256, sm.sha256, 32);
  }

  // Build open-addressed power-of-2 symbol hash table (load factor <= 0.5).
  const uint32_t sym_cap = nextPowerOfTwo32(static_cast<uint64_t>(sorted_syms.size()) * 2ULL);
  const uint32_t sym_mask = sym_cap - 1;
  std::vector<ManifestSymbolEntry> sym_table(sym_cap);
  std::memset(sym_table.data(), 0, sym_table.size() * sizeof(ManifestSymbolEntry));

  for (const auto& ws : sorted_syms) {
    uint64_t h = ws.name_hash;
    uint32_t idx = static_cast<uint32_t>(h) & sym_mask;
    while (sym_table[idx].name_hash != 0) {
      idx = (idx + 1) & sym_mask;
    }
    ManifestSymbolEntry entry{};
    entry.name_hash = h;
    entry.name_str_off = strpool.appendUnique(ws.name);
    entry.module_id = ws.module_id;
    entry.flags = ws.flags;
    entry.linkage = static_cast<uint8_t>(ws.linkage);
    entry.kind = static_cast<uint8_t>(ws.kind);
    sym_table[idx] = entry;
  }

  std::vector<ManifestStrEntry> ext_lib_entries;
  ext_lib_entries.reserve(external_libs_.size());
  for (const auto& lib : external_libs_) {
    ext_lib_entries.push_back({strpool.intern(lib), 0u});
  }

  std::vector<ManifestStrEntry> rpath_entries;
  rpath_entries.reserve(rpaths_.size());
  for (const auto& rp : rpaths_) {
    rpath_entries.push_back({strpool.intern(rp), 0u});
  }

  std::vector<ManifestCustomSectionEntry> custom_sec_table;
  custom_sec_table.reserve(custom_section_entries.size());
  for (const auto& [sec, mid] : custom_section_entries) {
    custom_sec_table.push_back({strpool.intern(sec), mid});
  }

  std::vector<ManifestStrEntry> native_tls_entries;
  native_tls_entries.reserve(native_tls_syms.size());
  for (const auto& s : native_tls_syms) {
    native_tls_entries.push_back({strpool.intern(s), 0u});
  }

  // Compute 8-byte aligned layout offsets.
  ManifestHeader hdr{};
  std::memcpy(hdr.magic, kManifestMagic, sizeof(kManifestMagic));
  hdr.version = kManifestVersion;
  hdr.flags = 0;

  uint64_t off = alignUp64(sizeof(ManifestHeader), 8);

  hdr.modules_offset = off;
  hdr.module_count = static_cast<uint32_t>(mod_entries.size());
  off = alignUp64(off + mod_entries.size() * sizeof(ManifestModuleEntry), 8);

  hdr.sym_table_offset = off;
  hdr.sym_table_capacity = sym_cap;
  hdr.sym_count = static_cast<uint32_t>(sorted_syms.size());
  off = alignUp64(off + sym_table.size() * sizeof(ManifestSymbolEntry), 8);

  hdr.ctors_offset = off;
  hdr.ctor_count = static_cast<uint32_t>(ctor_entries.size());
  off = alignUp64(off + ctor_entries.size() * sizeof(ManifestCtorEntry), 8);

  hdr.ext_libs_offset = off;
  hdr.ext_lib_count = static_cast<uint32_t>(ext_lib_entries.size());
  off = alignUp64(off + ext_lib_entries.size() * sizeof(ManifestStrEntry), 8);

  hdr.rpaths_offset = off;
  hdr.rpath_count = static_cast<uint32_t>(rpath_entries.size());
  off = alignUp64(off + rpath_entries.size() * sizeof(ManifestStrEntry), 8);

  hdr.custom_sections_offset = off;
  hdr.custom_section_count = static_cast<uint32_t>(custom_sec_table.size());
  off = alignUp64(off + custom_sec_table.size() * sizeof(ManifestCustomSectionEntry), 8);

  hdr.native_tls_syms_offset = off;
  hdr.native_tls_sym_count = static_cast<uint32_t>(native_tls_entries.size());
  off = alignUp64(off + native_tls_entries.size() * sizeof(ManifestStrEntry), 8);

  hdr.string_table_offset = off;
  hdr.string_table_size = strpool.data().size();
  hdr.base_dir_str_off = base_dir_off;
  hdr.entry_sym_str_off = entry_sym_off;

  // Ensure parent directory exists and write atomically via temp file + rename.
  fs::path out_path(opts_.output_manifest_path);
  if (out_path.has_parent_path()) {
    std::error_code ec;
    fs::create_directories(out_path.parent_path(), ec);
  }
  std::string tmp_path =
      opts_.output_manifest_path + ".tmp." + std::to_string(static_cast<long>(::getpid()));

  {
    std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
      return Error::make(ErrorCode::IOError,
                         "Failed to create temp manifest '" + tmp_path + "': " +
                             std::strerror(errno));
    }

    uint64_t written = 0;
    auto pad_to = [&](uint64_t target) {
      static const char zeros[8] = {};
      if (target > written) {
        uint64_t diff = target - written;
        while (diff > 0) {
          uint64_t chunk = std::min<uint64_t>(diff, sizeof(zeros));
          ofs.write(zeros, static_cast<std::streamsize>(chunk));
          written += chunk;
          diff -= chunk;
        }
      }
    };
    auto write_bytes = [&](const void* ptr, size_t n) {
      if (n == 0) return;
      ofs.write(static_cast<const char*>(ptr), static_cast<std::streamsize>(n));
      written += n;
    };

    write_bytes(&hdr, sizeof(hdr));
    pad_to(hdr.modules_offset);
    write_bytes(mod_entries.data(), mod_entries.size() * sizeof(ManifestModuleEntry));
    pad_to(hdr.sym_table_offset);
    write_bytes(sym_table.data(), sym_table.size() * sizeof(ManifestSymbolEntry));
    pad_to(hdr.ctors_offset);
    write_bytes(ctor_entries.data(), ctor_entries.size() * sizeof(ManifestCtorEntry));
    pad_to(hdr.ext_libs_offset);
    write_bytes(ext_lib_entries.data(), ext_lib_entries.size() * sizeof(ManifestStrEntry));
    pad_to(hdr.rpaths_offset);
    write_bytes(rpath_entries.data(), rpath_entries.size() * sizeof(ManifestStrEntry));
    pad_to(hdr.custom_sections_offset);
    write_bytes(custom_sec_table.data(),
                custom_sec_table.size() * sizeof(ManifestCustomSectionEntry));
    pad_to(hdr.native_tls_syms_offset);
    write_bytes(native_tls_entries.data(), native_tls_entries.size() * sizeof(ManifestStrEntry));
    pad_to(hdr.string_table_offset);
    write_bytes(strpool.data().data(), strpool.data().size());

    ofs.flush();
    if (!ofs) {
      ofs.close();
      std::error_code ec;
      fs::remove(tmp_path, ec);
      return Error::make(ErrorCode::IOError,
                         "Write error while writing manifest '" + tmp_path + "'");
    }
  }

  std::error_code ren_ec;
  fs::rename(tmp_path, opts_.output_manifest_path, ren_ec);
  if (ren_ec) {
    std::error_code rm_ec;
    fs::remove(tmp_path, rm_ec);
    return Error::make(ErrorCode::IOError,
                       "Failed to atomically rename manifest to '" +
                           opts_.output_manifest_path + "': " + ren_ec.message());
  }

  const auto t_phase5 = Clock::now();

  // Phase 5b: Persist incremental scan cache sidecar only when missing or updated.
  uint32_t direct_unit_count = 0;
  for (const auto& u : units) {
    if ((u.base_flags & (kModFlagIsArchiveMember | kModFlagIsThinArchive)) == 0) {
      ++direct_unit_count;
    }
  }
  const bool need_cache_write =
      use_scan_cache &&
      (!scan_cache.loaded() || stats.cache_misses > 0 || archive_dirty ||
       ctor_prios_updated.load(std::memory_order_relaxed) ||
       scan_cache.directUnitCount() != direct_unit_count ||
       scan_cache.archiveCount() != archive_records.size());
  if (need_cache_write) {
    if (!writeScanCache(scan_cache_path, base_dir, archive_records, units,
                        outcomes, unit_ctor_mutated, all_modules, unit_to_modules,
                        stats.cache_misses,
                        scan_cache.loaded() ? &scan_cache : nullptr)) {
      LLVMVM_LOG_WARN("index", "Failed to write scan cache '" << scan_cache_path << "'");
    }
  }
  scan_cache.close();

  const auto t_end = Clock::now();
  LLVMVM_LOG_INFO("index",
                  "Phase timings: expand="
                      << std::chrono::duration<double>(t_phase1 - t_start).count()
                      << "s scan=" << std::chrono::duration<double>(t_phase2 - t_phase1).count()
                      << "s resolve+ctors="
                      << std::chrono::duration<double>(t_phase34 - t_phase2).count()
                      << "s write_manifest="
                      << std::chrono::duration<double>(t_phase5 - t_phase34).count()
                      << "s write_scancache="
                      << std::chrono::duration<double>(t_end - t_phase5).count()
                      << "s (wrote=" << (need_cache_write ? 1 : 0) << ")");
  stats.elapsed_seconds = std::chrono::duration<double>(t_end - t_start).count();
  return stats;
}

}  // namespace llvmvm::index
