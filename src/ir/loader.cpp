#include "llvmvm/ir/loader.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/BinaryFormat/ELF.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IRReader/IRReader.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ELF.h>
#include <llvm/Object/ELFTypes.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/SourceMgr.h>

namespace llvmvm::ir {

namespace {

std::string computeSha256Hex(llvm::StringRef data) {
  auto digest = llvm::SHA256::hash(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(data.data()),
                              data.size()));
  return llvm::toHex(digest, /*LowerCase=*/true);
}

std::string llvmErrToString(llvm::Error err) {
  std::string out;
  llvm::handleAllErrors(std::move(err), [&](const llvm::ErrorInfoBase& info) {
    if (!out.empty()) out.append("; ");
    out.append(info.message());
  });
  return out;
}

bool isRawBitcodeMagic(llvm::StringRef bytes) {
  if (bytes.size() < 4) return false;
  const auto* p = reinterpret_cast<const uint8_t*>(bytes.data());
  // Standard LLVM bitcode: 'B', 'C', 0xC0, 0xDE
  if (p[0] == 0x42 && p[1] == 0x43 && p[2] == 0xC0 && p[3] == 0xDE) return true;
  // Darwin/wrapper bitcode: 0xDE, 0xC0, 0x17, 0x0B (0x0B17C0DE LE)
  if (p[0] == 0xDE && p[1] == 0xC0 && p[2] == 0x17 && p[3] == 0x0B) return true;
  return false;
}

bool isElfMagic(llvm::StringRef bytes) {
  return bytes.size() >= 4 && bytes[0] == 0x7f && bytes[1] == 'E' &&
         bytes[2] == 'L' && bytes[3] == 'F';
}

bool isArchiveMagic(llvm::StringRef bytes) {
  return bytes.size() >= 8 &&
         (bytes.starts_with("!<arch>\n") || bytes.starts_with("!<thin>\n"));
}

bool looksLikeTextualIR(llvm::StringRef bytes, std::string_view path_hint) {
  if (path_hint.ends_with(".ll")) return true;
  // Skip leading whitespace and check for common LLVM IR tokens.
  size_t i = 0;
  while (i < bytes.size() &&
         std::isspace(static_cast<unsigned char>(bytes[i]))) {
    ++i;
  }
  if (i >= bytes.size()) return false;
  llvm::StringRef rest = bytes.substr(i);
  if (rest.starts_with(";") || rest.starts_with("source_filename") ||
      rest.starts_with("target ") || rest.starts_with("define ") ||
      rest.starts_with("declare ") || rest.starts_with("@") ||
      rest.starts_with("%") || rest.starts_with("!")) {
    // Reject obvious binary files containing NUL bytes in prefix.
    size_t check_len = std::min<size_t>(bytes.size(), 512);
    for (size_t k = 0; k < check_len; ++k) {
      if (bytes[k] == '\0') return false;
    }
    return true;
  }
  return false;
}

// Extracts `.llvmbc` or `.llvm.lto` section payload from an ELF64LE object.
Result<llvm::StringRef> extractEmbeddedBitcodeSection(
    llvm::MemoryBufferRef elf_buf, bool* is_fat_lto = nullptr) {
  auto elf_or_err = llvm::object::ELF64LEFile::create(elf_buf.getBuffer());
  if (!elf_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to parse ELF object: " +
                           llvmErrToString(elf_or_err.takeError()));
  }
  auto& elf = *elf_or_err;
  auto sections_or_err = elf.sections();
  if (!sections_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to read ELF sections: " +
                           llvmErrToString(sections_or_err.takeError()));
  }
  for (const auto& sec : *sections_or_err) {
    auto name_or_err = elf.getSectionName(sec);
    if (!name_or_err) {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    llvm::StringRef name = *name_or_err;
    if (name == ".llvmbc" || name == ".llvm.lto") {
      auto contents_or_err = elf.getSectionContents(sec);
      if (!contents_or_err) {
        return Error::make(ErrorCode::ParseError,
                           "Failed to read " + name.str() + " section: " +
                               llvmErrToString(contents_or_err.takeError()));
      }
      if (is_fat_lto) *is_fat_lto = (name == ".llvm.lto");
      auto arr = *contents_or_err;
      return llvm::StringRef(reinterpret_cast<const char*>(arr.data()),
                             arr.size());
    }
  }
  return Error::make(ErrorCode::NotFound,
                     "No .llvmbc or .llvm.lto section in ELF object");
}

Result<std::unique_ptr<llvm::Module>> parseTextualIRModule(
    llvm::MemoryBufferRef buf, llvm::LLVMContext& ctx) {
  llvm::SMDiagnostic diag;
  auto mod = llvm::parseIR(buf, diag, ctx);
  if (!mod) {
    std::string msg;
    llvm::raw_string_ostream os(msg);
    diag.print("llvmvm", os);
    return Error::make(ErrorCode::ParseError,
                       "Failed to parse textual IR: " + msg);
  }
  return mod;
}

}  // namespace

InputKind BitcodeLoader::detectKind(llvm::MemoryBufferRef buf,
                                    std::string_view path_hint) {
  llvm::StringRef bytes = buf.getBuffer();
  if (bytes.empty()) return InputKind::Unknown;

  if (isArchiveMagic(bytes)) {
    if (path_hint.ends_with(".rlib")) return InputKind::RustRlib;
    return InputKind::Archive;
  }

  if (isRawBitcodeMagic(bytes)) {
    auto mods_or_err = llvm::getBitcodeModuleList(buf);
    if (!mods_or_err) {
      llvm::consumeError(mods_or_err.takeError());
      return InputKind::Bitcode;
    }
    return mods_or_err->size() > 1 ? InputKind::SplitLTOBitcode
                                   : InputKind::Bitcode;
  }

  if (isElfMagic(bytes)) {
    auto elf_or_err = llvm::object::ELF64LEFile::create(bytes);
    if (!elf_or_err) {
      llvm::consumeError(elf_or_err.takeError());
      return InputKind::NativeElf;
    }
    auto sections_or_err = elf_or_err->sections();
    if (!sections_or_err) {
      llvm::consumeError(sections_or_err.takeError());
      return InputKind::NativeElf;
    }
    bool has_llvmbc = false;
    bool has_llvm_lto = false;
    for (const auto& sec : *sections_or_err) {
      auto name_or_err = elf_or_err->getSectionName(sec);
      if (!name_or_err) {
        llvm::consumeError(name_or_err.takeError());
        continue;
      }
      if (*name_or_err == ".llvmbc") {
        has_llvmbc = true;
      } else if (*name_or_err == ".llvm.lto") {
        has_llvm_lto = true;
      }
    }
    if (has_llvmbc) return InputKind::EmbeddedLLVMBc;
    if (has_llvm_lto) return InputKind::FatLTO;
    return InputKind::NativeElf;
  }

  if (looksLikeTextualIR(bytes, path_hint)) {
    return InputKind::TextualIR;
  }

  return InputKind::Unknown;
}

Result<std::vector<LoadedIRModule>> BitcodeLoader::loadModulesFromFile(
    const std::string& file_path, llvm::LLVMContext& ctx) {
  auto buf_or_ec = llvm::MemoryBuffer::getFile(file_path);
  if (!buf_or_ec) {
    return Error::make(ErrorCode::IOError,
                       "Failed to read file '" + file_path +
                           "': " + buf_or_ec.getError().message());
  }
  llvm::MemoryBufferRef buf_ref = (*buf_or_ec)->getMemBufferRef();
  const std::string file_sha = computeSha256Hex(buf_ref.getBuffer());
  InputKind kind = detectKind(buf_ref, file_path);

  if (kind == InputKind::TextualIR) {
    auto mod_res = parseTextualIRModule(buf_ref, ctx);
    if (!mod_res.ok()) return mod_res.error();
    LoadedIRModule loaded;
    loaded.module = std::move(mod_res.value());
    loaded.sub_module_index = 0;
    loaded.bitcode_sha256 = file_sha;
    loaded.is_split_lto = false;
    std::vector<LoadedIRModule> out;
    out.push_back(std::move(loaded));
    return out;
  }

  llvm::MemoryBufferRef bc_ref = buf_ref;
  if (kind == InputKind::EmbeddedLLVMBc || kind == InputKind::FatLTO) {
    auto sec_res = extractEmbeddedBitcodeSection(buf_ref);
    if (!sec_res.ok()) return sec_res.error();
    bc_ref = llvm::MemoryBufferRef(sec_res.value(), file_path);
  } else if (kind != InputKind::Bitcode && kind != InputKind::SplitLTOBitcode) {
    return Error::make(ErrorCode::Unsupported,
                       "File '" + file_path + "' does not contain LLVM IR/bitcode");
  }

  auto bc_mods_or_err = llvm::getBitcodeModuleList(bc_ref);
  if (!bc_mods_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to enumerate bitcode modules in '" + file_path +
                           "': " + llvmErrToString(bc_mods_or_err.takeError()));
  }

  auto& bc_mods = *bc_mods_or_err;
  if (bc_mods.empty()) {
    return Error::make(ErrorCode::ParseError,
                       "Bitcode file '" + file_path + "' contains 0 modules");
  }

  const bool is_split = bc_mods.size() > 1;
  std::vector<LoadedIRModule> results;
  results.reserve(bc_mods.size());
  for (uint32_t i = 0; i < static_cast<uint32_t>(bc_mods.size()); ++i) {
    auto mod_or_err = bc_mods[i].parseModule(ctx);
    if (!mod_or_err) {
      return Error::make(ErrorCode::ParseError,
                         "Failed to parse bitcode sub-module #" +
                             std::to_string(i) + " in '" + file_path +
                             "': " + llvmErrToString(mod_or_err.takeError()));
    }
    LoadedIRModule loaded;
    loaded.module = std::move(*mod_or_err);
    loaded.sub_module_index = i;
    loaded.bitcode_sha256 = file_sha;
    loaded.is_split_lto = is_split;
    results.push_back(std::move(loaded));
  }
  return results;
}

Result<LoadedIRModule> BitcodeLoader::loadSubModuleFromMemory(
    llvm::MemoryBufferRef buf,
    uint32_t sub_module_index,
    llvm::LLVMContext& ctx,
    std::string_view source_name) {
  const std::string buf_sha = computeSha256Hex(buf.getBuffer());
  std::string_view hint =
      source_name.empty() ? std::string_view(buf.getBufferIdentifier())
                          : source_name;
  InputKind kind = detectKind(buf, hint);

  if (kind == InputKind::TextualIR) {
    if (sub_module_index != 0) {
      return Error::make(ErrorCode::InvalidArgument,
                         "Textual IR only has sub_module_index 0, requested " +
                             std::to_string(sub_module_index));
    }
    auto mod_res = parseTextualIRModule(buf, ctx);
    if (!mod_res.ok()) return mod_res.error();
    if (!source_name.empty() && mod_res.value()->getModuleIdentifier().empty()) {
      mod_res.value()->setModuleIdentifier(std::string(source_name));
    }
    LoadedIRModule loaded;
    loaded.module = std::move(mod_res.value());
    loaded.sub_module_index = 0;
    loaded.bitcode_sha256 = buf_sha;
    loaded.is_split_lto = false;
    return loaded;
  }

  llvm::MemoryBufferRef bc_ref = buf;
  if (kind == InputKind::EmbeddedLLVMBc || kind == InputKind::FatLTO) {
    auto sec_res = extractEmbeddedBitcodeSection(buf);
    if (!sec_res.ok()) return sec_res.error();
    bc_ref = llvm::MemoryBufferRef(
        sec_res.value(),
        source_name.empty() ? buf.getBufferIdentifier()
                            : llvm::StringRef(source_name.data(), source_name.size()));
  } else if (kind != InputKind::Bitcode && kind != InputKind::SplitLTOBitcode) {
    return Error::make(ErrorCode::Unsupported,
                       "Memory buffer '" + std::string(hint) +
                           "' does not contain LLVM IR/bitcode");
  }

  auto bc_mods_or_err = llvm::getBitcodeModuleList(bc_ref);
  if (!bc_mods_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to enumerate bitcode modules in '" +
                           std::string(hint) +
                           "': " + llvmErrToString(bc_mods_or_err.takeError()));
  }

  auto& bc_mods = *bc_mods_or_err;
  if (sub_module_index >= bc_mods.size()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "Requested sub_module_index " +
                           std::to_string(sub_module_index) + " out of range (" +
                           std::to_string(bc_mods.size()) + " modules) in '" +
                           std::string(hint) + "'");
  }

  auto mod_or_err = bc_mods[sub_module_index].parseModule(ctx);
  if (!mod_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to parse bitcode sub-module #" +
                           std::to_string(sub_module_index) + " in '" +
                           std::string(hint) +
                           "': " + llvmErrToString(mod_or_err.takeError()));
  }

  if (!source_name.empty() && (*mod_or_err)->getModuleIdentifier().empty()) {
    (*mod_or_err)->setModuleIdentifier(std::string(source_name));
  }

  LoadedIRModule loaded;
  loaded.module = std::move(*mod_or_err);
  loaded.sub_module_index = sub_module_index;
  loaded.bitcode_sha256 = buf_sha;
  loaded.is_split_lto = bc_mods.size() > 1;
  return loaded;
}

Result<std::unique_ptr<llvm::MemoryBuffer>> BitcodeLoader::readArchiveMemberBytes(
    const std::string& archive_path,
    const std::string& member_name,
    uint64_t member_offset,
    uint64_t member_size,
    bool is_thin_archive) {
  // GNU thin archive path: member_name is a file path relative to archive's parent dir.
  if (is_thin_archive) {
    std::filesystem::path mp(member_name);
    if (!mp.is_absolute()) {
      mp = std::filesystem::path(archive_path).parent_path() / mp;
    }
    auto buf_or_ec = llvm::MemoryBuffer::getFile(mp.string());
    if (!buf_or_ec) {
      return Error::make(ErrorCode::IOError,
                         "Failed to read thin archive member '" + mp.string() +
                             "': " + buf_or_ec.getError().message());
    }
    return std::move(*buf_or_ec);
  }

  // O(1) direct pread path when exact offset and size are recorded in the manifest.
  if (member_size > 0) {
    int fd = ::open(archive_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      return Error::make(ErrorCode::IOError,
                         "Failed to open archive '" + archive_path +
                             "': " + std::strerror(errno));
    }
    std::string id = archive_path + "(" + member_name + ")";
    auto buf = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(member_size, id);
    char* dst = buf->getBufferStart();
    uint64_t remaining = member_size;
    uint64_t off = member_offset;
    while (remaining > 0) {
      ssize_t n = ::pread(fd, dst, remaining, static_cast<off_t>(off));
      if (n < 0) {
        if (errno == EINTR) continue;
        int saved_errno = errno;
        ::close(fd);
        return Error::make(ErrorCode::IOError,
                           "pread failed on '" + archive_path +
                               "': " + std::strerror(saved_errno));
      }
      if (n == 0) {
        ::close(fd);
        return Error::make(ErrorCode::IOError,
                           "Unexpected EOF reading member '" + member_name +
                               "' from '" + archive_path + "'");
      }
      dst += n;
      off += static_cast<uint64_t>(n);
      remaining -= static_cast<uint64_t>(n);
    }
    ::close(fd);
    return std::unique_ptr<llvm::MemoryBuffer>(std::move(buf));
  }

  // Fallback: scan archive headers with llvm::object::Archive.
  auto ar_buf_or_ec = llvm::MemoryBuffer::getFile(archive_path);
  if (!ar_buf_or_ec) {
    return Error::make(ErrorCode::IOError,
                       "Failed to read archive '" + archive_path +
                           "': " + ar_buf_or_ec.getError().message());
  }
  auto archive_or_err =
      llvm::object::Archive::create((*ar_buf_or_ec)->getMemBufferRef());
  if (!archive_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "Failed to parse archive '" + archive_path +
                           "': " + llvmErrToString(archive_or_err.takeError()));
  }

  llvm::Error iter_err = llvm::Error::success();
  for (const auto& child : (*archive_or_err)->children(iter_err)) {
    auto name_or_err = child.getName();
    if (!name_or_err) {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    if (*name_or_err == member_name) {
      auto child_buf_or_err = child.getBuffer();
      if (!child_buf_or_err) {
        return Error::make(ErrorCode::ParseError,
                           "Failed to read archive member '" + member_name +
                               "': " +
                               llvmErrToString(child_buf_or_err.takeError()));
      }
      std::string id = archive_path + "(" + member_name + ")";
      return llvm::MemoryBuffer::getMemBufferCopy(*child_buf_or_err, id);
    }
  }
  if (iter_err) {
    return Error::make(ErrorCode::ParseError,
                       "Archive iteration error on '" + archive_path +
                           "': " + llvmErrToString(std::move(iter_err)));
  }
  return Error::make(ErrorCode::NotFound,
                     "Archive member '" + member_name + "' not found in '" +
                         archive_path + "'");
}

namespace {

// Returns Error::success() with a null buffer if `raw_elf` is already normalized
// (no SHT_CREL sections and no mismatched SHF_ALLOC|SHF_WRITE|SHF_EXECINSTR flags
// across duplicate section names), allowing owning callers to avoid copying.
Result<std::unique_ptr<llvm::MemoryBuffer>> normalizeElfIfNeeded(
    llvm::MemoryBufferRef raw_elf) {
  llvm::StringRef raw_bytes = raw_elf.getBuffer();
  if (!isElfMagic(raw_bytes)) {
    return Error::make(ErrorCode::ParseError,
                       "normalizeNativeElfObject: buffer is not an ELF object");
  }

  auto elf_or_err = llvm::object::ELF64LEFile::create(raw_bytes);
  if (!elf_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "normalizeNativeElfObject: invalid ELF64LE object: " +
                           llvmErrToString(elf_or_err.takeError()));
  }
  const auto& elf = *elf_or_err;

  auto sections_or_err = elf.sections();
  if (!sections_or_err) {
    return Error::make(ErrorCode::ParseError,
                       "normalizeNativeElfObject: failed to read section headers: " +
                           llvmErrToString(sections_or_err.takeError()));
  }
  const auto& sections = *sections_or_err;

  // Check if any SHT_CREL sections exist or if duplicate section names have
  // mismatched (SHF_ALLOC | SHF_WRITE | SHF_EXECINSTR) permissions (e.g.
  // `protected_memory` emitted with both `"a"` and `"aw"` flags).
  // Uses DenseMap<StringRef, uint64_t> pointing directly into the ELF shstrtab
  // to avoid per-section std::string heap allocations.
  constexpr uint64_t kProtFlagMask =
      llvm::ELF::SHF_ALLOC | llvm::ELF::SHF_WRITE | llvm::ELF::SHF_EXECINSTR;
  bool has_crel = false;
  bool has_perm_mismatch = false;

  llvm::StringRef shstrtab;
  if (auto str_or_err = elf.getSectionStringTable(sections)) {
    shstrtab = *str_or_err;
  } else {
    llvm::consumeError(str_or_err.takeError());
  }

  llvm::DenseMap<llvm::StringRef, uint64_t> section_flag_union;
  section_flag_union.reserve(sections.size() / 2 + 16);
  llvm::SmallVector<llvm::StringRef, 0> section_names;
  section_names.resize(sections.size());

  for (size_t i = 0; i < sections.size(); ++i) {
    const auto& sec = sections[i];
    if (sec.sh_type == llvm::ELF::SHT_CREL) {
      has_crel = true;
      continue;
    }
    if ((sec.sh_flags & llvm::ELF::SHF_ALLOC) == 0 ||
        sec.sh_type == llvm::ELF::SHT_NULL ||
        sec.sh_type == llvm::ELF::SHT_RELA ||
        sec.sh_type == llvm::ELF::SHT_REL ||
        sec.sh_type == llvm::ELF::SHT_SYMTAB ||
        sec.sh_type == llvm::ELF::SHT_STRTAB ||
        sec.sh_type == llvm::ELF::SHT_GROUP) {
      continue;
    }
    llvm::StringRef sname;
    if (!shstrtab.empty() && sec.sh_name < shstrtab.size()) {
      const char* p = shstrtab.data() + sec.sh_name;
      sname = llvm::StringRef(p, ::strnlen(p, shstrtab.size() - sec.sh_name));
    } else if (auto name_or_err = elf.getSectionName(sec)) {
      sname = *name_or_err;
    } else {
      llvm::consumeError(name_or_err.takeError());
      continue;
    }
    if (sname.empty()) continue;
    section_names[i] = sname;
    const uint64_t pflags = sec.sh_flags & kProtFlagMask;
    auto [it, inserted] = section_flag_union.try_emplace(sname, pflags);
    if (!inserted && it->second != pflags) {
      it->second |= pflags;
      has_perm_mismatch = true;
    }
  }

  if (!has_crel && !has_perm_mismatch) {
    return std::unique_ptr<llvm::MemoryBuffer>(nullptr);
  }

  using Elf_Ehdr = llvm::object::ELF64LE::Ehdr;
  using Elf_Shdr = llvm::object::ELF64LE::Shdr;
  using Elf_Rela = llvm::object::ELF64LE::Rela;

  if (raw_bytes.size() < sizeof(Elf_Ehdr)) {
    return Error::make(ErrorCode::ParseError,
                       "normalizeNativeElfObject: ELF truncated");
  }

  // Fast path: only section permission unification needed (no SHT_CREL expansion).
  if (!has_crel && has_perm_mismatch) {
    auto copy = llvm::WritableMemoryBuffer::getNewUninitMemBuffer(
        raw_bytes.size(), raw_elf.getBufferIdentifier());
    std::memcpy(copy->getBufferStart(), raw_bytes.data(), raw_bytes.size());
    const auto& ehdr = elf.getHeader();
    if (ehdr.e_shoff + sections.size() * sizeof(Elf_Shdr) <= raw_bytes.size()) {
      auto* shdrs =
          reinterpret_cast<Elf_Shdr*>(copy->getBufferStart() + ehdr.e_shoff);
      for (size_t i = 0; i < sections.size(); ++i) {
        if (section_names[i].empty()) continue;
        shdrs[i].sh_flags |= section_flag_union[section_names[i]];
      }
    }
    return std::unique_ptr<llvm::MemoryBuffer>(std::move(copy));
  }

  const size_t num_sections = sections.size();
  std::vector<Elf_Shdr> new_shdrs(sections.begin(), sections.end());
  if (has_perm_mismatch) {
    for (size_t i = 0; i < num_sections; ++i) {
      if (section_names[i].empty()) continue;
      new_shdrs[i].sh_flags |= section_flag_union[section_names[i]];
    }
  }

  // Resolve shstrndx (handling extended SHN_XINDEX if >= SHN_LORESERVE).
  uint32_t shstrndx = elf.getHeader().e_shstrndx;
  if (shstrndx == llvm::ELF::SHN_XINDEX && !sections.empty()) {
    shstrndx = sections[0].sh_link;
  }

  // Decode all SHT_CREL sections into Elf64_Rela arrays.
  struct DecodedRelaSection {
    size_t sec_index = 0;
    std::vector<Elf_Rela> relas;
    std::string new_name;
  };
  std::vector<DecodedRelaSection> converted;

  for (size_t i = 0; i < num_sections; ++i) {
    if (sections[i].sh_type != llvm::ELF::SHT_CREL) continue;

    auto crels_or_err = elf.crels(sections[i]);
    if (!crels_or_err) {
      return Error::make(ErrorCode::ParseError,
                         "normalizeNativeElfObject: failed to decode SHT_CREL "
                         "section #" +
                             std::to_string(i) + ": " +
                             llvmErrToString(crels_or_err.takeError()));
    }

    DecodedRelaSection dec;
    dec.sec_index = i;
    const auto& [rels, relas] = *crels_or_err;
    if (!relas.empty()) {
      dec.relas = relas;
    } else if (!rels.empty()) {
      dec.relas.reserve(rels.size());
      for (const auto& r : rels) {
        Elf_Rela ra{};
        ra.r_offset = r.r_offset;
        ra.r_info = r.r_info;
        ra.r_addend = 0;
        dec.relas.push_back(ra);
      }
    }

    auto name_or_err = elf.getSectionName(sections[i]);
    if (name_or_err) {
      llvm::StringRef orig_name = *name_or_err;
      if (orig_name.starts_with(".crel.")) {
        dec.new_name = (".rela." + orig_name.substr(6)).str();
      }
    } else {
      llvm::consumeError(name_or_err.takeError());
    }
    converted.push_back(std::move(dec));
  }

  // Build normalized ELF buffer:
  // 1. Keep original bytes [0..orig_size) verbatim so all existing section offsets stay valid.
  // 2. Append expanded shstrtab (if any `.crel.*` -> `.rela.*` names added; keeps all old
  //    string offsets intact, which is critical because Chromium shares `.strtab` for both
  //    section names and symbol names!).
  // 3. Append each decoded SHT_RELA payload (8-byte aligned) and rewrite its section header
  //    in place (keeping section indices, sh_link, sh_info, and sh_flags intact!).
  // 4. Append the updated section header table (8-byte aligned) and update ehdr.e_shoff.
  std::vector<char> out;
  size_t extra_bytes = num_sections * sizeof(Elf_Shdr) + 4096;
  for (const auto& dec : converted) {
    extra_bytes += dec.relas.size() * sizeof(Elf_Rela) + 64;
  }
  out.reserve(raw_bytes.size() + extra_bytes);
  out.insert(out.end(), raw_bytes.begin(), raw_bytes.end());

  auto padTo = [&](size_t align) {
    size_t aligned = llvm::alignTo(out.size(), align);
    if (aligned > out.size()) out.resize(aligned, 0);
  };

  // Update shstrtab with `.rela.*` names if valid.
  if (shstrndx > 0 && shstrndx < num_sections &&
      new_shdrs[shstrndx].sh_type == llvm::ELF::SHT_STRTAB) {
    bool need_strtab_append = false;
    for (const auto& dec : converted) {
      if (!dec.new_name.empty()) {
        need_strtab_append = true;
        break;
      }
    }
    if (need_strtab_append) {
      auto strtab_or_err = elf.getSectionContents(sections[shstrndx]);
      if (strtab_or_err) {
        padTo(8);
        const uint64_t new_strtab_off = out.size();
        const auto orig_strtab = *strtab_or_err;
        out.insert(out.end(),
                   reinterpret_cast<const char*>(orig_strtab.begin()),
                   reinterpret_cast<const char*>(orig_strtab.end()));
        // Guarantee trailing NUL before appending new strings.
        if (out.size() == new_strtab_off || out.back() != '\0') {
          out.push_back('\0');
        }
        for (const auto& dec : converted) {
          if (dec.new_name.empty()) continue;
          uint32_t name_off =
              static_cast<uint32_t>(out.size() - new_strtab_off);
          out.insert(out.end(), dec.new_name.begin(), dec.new_name.end());
          out.push_back('\0');
          new_shdrs[dec.sec_index].sh_name = name_off;
        }
        new_shdrs[shstrndx].sh_offset = new_strtab_off;
        new_shdrs[shstrndx].sh_size = out.size() - new_strtab_off;
      } else {
        llvm::consumeError(strtab_or_err.takeError());
      }
    }
  }

  // Append SHT_RELA tables and patch section headers.
  for (const auto& dec : converted) {
    padTo(8);
    const uint64_t rela_off = out.size();
    const size_t rela_bytes = dec.relas.size() * sizeof(Elf_Rela);
    if (rela_bytes > 0) {
      const auto* src = reinterpret_cast<const char*>(dec.relas.data());
      out.insert(out.end(), src, src + rela_bytes);
    }
    Elf_Shdr& sh = new_shdrs[dec.sec_index];
    sh.sh_type = llvm::ELF::SHT_RELA;
    sh.sh_offset = rela_off;
    sh.sh_size = rela_bytes;
    sh.sh_entsize = sizeof(Elf_Rela);
    sh.sh_addralign = 8;
    // Preserve sh_flags (SHF_INFO_LINK), sh_link (.symtab), sh_info (target section).
  }

  // Append updated section header table.
  padTo(8);
  const uint64_t new_shoff = out.size();
  const size_t shdrs_bytes = new_shdrs.size() * sizeof(Elf_Shdr);
  const auto* shdrs_src = reinterpret_cast<const char*>(new_shdrs.data());
  out.insert(out.end(), shdrs_src, shdrs_src + shdrs_bytes);

  // Patch ELF header e_shoff (and ensure e_shentsize matches Elf_Shdr).
  auto* ehdr = reinterpret_cast<Elf_Ehdr*>(out.data());
  ehdr->e_shoff = new_shoff;
  ehdr->e_shentsize = sizeof(Elf_Shdr);

  return llvm::MemoryBuffer::getMemBufferCopy(
      llvm::StringRef(out.data(), out.size()), raw_elf.getBufferIdentifier());
}

}  // namespace

Result<std::unique_ptr<llvm::MemoryBuffer>>
BitcodeLoader::normalizeNativeElfObject(llvm::MemoryBufferRef raw_elf) {
  auto res = normalizeElfIfNeeded(raw_elf);
  if (!res.ok()) return res;
  if (res.value()) return res;
  return llvm::MemoryBuffer::getMemBufferCopy(raw_elf.getBuffer(),
                                              raw_elf.getBufferIdentifier());
}

Result<std::unique_ptr<llvm::MemoryBuffer>>
BitcodeLoader::normalizeElfBuffer(std::unique_ptr<llvm::MemoryBuffer> raw_elf) {
  if (!raw_elf) {
    return Error::make(ErrorCode::InvalidArgument,
                       "normalizeElfBuffer: null buffer");
  }
  auto res = normalizeElfIfNeeded(raw_elf->getMemBufferRef());
  if (!res.ok()) return res;
  if (res.value()) return res;
  return raw_elf;
}

}  // namespace llvmvm::ir
