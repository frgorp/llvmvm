#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvm {
class LLVMContext;
class MemoryBuffer;
class MemoryBufferRef;
class Module;
}  // namespace llvm

namespace llvmvm::ir {

enum class InputKind : uint8_t {
  Unknown = 0,
  TextualIR,        // .ll
  Bitcode,          // Single-module LLVM bitcode (.bc / .o)
  SplitLTOBitcode,  // Multi-module -fsplit-lto-unit bitcode .o (2+ modules)
  EmbeddedLLVMBc,   // ELF .o with .llvmbc section
  FatLTO,           // ELF .o with .llvm.lto section
  NativeElf,        // Pure-asm native x86_64 ELF .o
  Archive,          // Standard or GNU thin .a archive
  RustRlib,         // Rust .rlib archive (contains .rcgu.o + lib.rmeta)
};

struct LoadedIRModule {
  std::unique_ptr<llvm::Module> module;
  uint32_t sub_module_index = 0;
  std::string bitcode_sha256;
  bool is_split_lto = false;
};

class BitcodeLoader {
 public:
  // Detects file format from magic bytes & ELF sections (never trusts extension alone).
  static InputKind detectKind(llvm::MemoryBufferRef buf, std::string_view path_hint = "");

  // Loads all LLVM IR modules contained in `file_path` (handles .ll, .bc, multi-module
  // -fsplit-lto-unit .o via llvm::getBitcodeModuleList(), and .llvmbc/.llvm.lto ELF sections).
  static Result<std::vector<LoadedIRModule>> loadModulesFromFile(
      const std::string& file_path,
      llvm::LLVMContext& ctx);

  // Loads a specific sub-module (by sub_module_index) from raw memory (e.g. archive member).
  static Result<LoadedIRModule> loadSubModuleFromMemory(
      llvm::MemoryBufferRef buf,
      uint32_t sub_module_index,
      llvm::LLVMContext& ctx,
      std::string_view source_name = "");

  // Loads raw bytes of an archive member (supporting both regular archives and GNU thin archives
  // `llvm-ar -T -S` without symbol tables).
  static Result<std::unique_ptr<llvm::MemoryBuffer>> readArchiveMemberBytes(
      const std::string& archive_path,
      const std::string& member_name,
      uint64_t member_offset,
      uint64_t member_size,
      bool is_thin_archive);

  // CRITICAL CHROMIUM COMPATIBILITY HELPER:
  // Chromium compiles Linux x64 `.S` assembly objects with `-Wa,--crel,--allow-experimental-crel`,
  // producing SHT_CREL relocation sections. LLVM 23 JITLink ONLY processes SHT_RELA and silently
  // skips SHT_CREL!
  // This helper inspects a native x86_64 ELF object buffer; if any SHT_CREL sections exist,
  // it decodes them via llvm::object::ELFFile::crels() and returns a normalized in-memory ELF
  // buffer with standard SHT_RELA sections ready for JITLink. Otherwise returns a copy/view.
  static Result<std::unique_ptr<llvm::MemoryBuffer>> normalizeNativeElfObject(
      llvm::MemoryBufferRef raw_elf);

  // Zero-copy owning variant of normalizeNativeElfObject(): returns `raw_elf` unchanged
  // without copying when no SHT_CREL sections or duplicate-section permission mismatches exist.
  static Result<std::unique_ptr<llvm::MemoryBuffer>> normalizeElfBuffer(
      std::unique_ptr<llvm::MemoryBuffer> raw_elf);
};

}  // namespace llvmvm::ir
