#pragma once

#include <cstdint>

namespace llvmvm::index {

inline constexpr char kManifestMagic[8] = {'L', 'L', 'V', 'M', 'V', 'M', '0', '1'};
inline constexpr uint32_t kManifestVersion = 1;

enum class ManifestModuleKind : uint8_t {
  Bitcode = 0,         // .bc, .ll, ThinLTO .o, or archive bitcode member
  NativeElf = 1,       // Pure-asm native x86_64 ELF .o
  EmbeddedBitcode = 2, // ELF .o containing .llvmbc or .llvm.lto
};

enum ManifestModuleFlags : uint32_t {
  kModFlagNone = 0,
  kModFlagHasCtors = 1u << 0,
  kModFlagHasDtors = 1u << 1,
  kModFlagIsArchiveMember = 1u << 2,
  kModFlagIsThinArchive = 1u << 3,
  kModFlagIsRustRlib = 1u << 4,
  kModFlagIsSplitLtoUnit = 1u << 5,
  kModFlagHasCustomSection = 1u << 6,
};

enum ManifestSymbolFlags : uint16_t {
  kSymFlagNone = 0,
  kSymFlagWeak = 1u << 0,
  kSymFlagCommon = 1u << 1,
  kSymFlagTls = 1u << 2,
  kSymFlagNativeTls = 1u << 3,   // Defined as STT_TLS in a native ELF .o (bypass emutls)
  kSymFlagFunction = 1u << 4,
  kSymFlagComdat = 1u << 5,
  kSymFlagAlias = 1u << 6,
};

#pragma pack(push, 1)

struct ManifestHeader {
  char magic[8];
  uint32_t version;
  uint32_t flags;
  uint64_t string_table_offset;
  uint64_t string_table_size;

  uint64_t modules_offset;
  uint32_t module_count;
  uint32_t reserved0;

  uint64_t sym_table_offset;      // Open-addressed power-of-two hash table
  uint32_t sym_table_capacity;    // Power of 2 (>= 2 * sym_count)
  uint32_t sym_count;

  uint64_t ctors_offset;
  uint32_t ctor_count;
  uint32_t reserved1;

  uint64_t ext_libs_offset;
  uint32_t ext_lib_count;
  uint32_t rpath_count;
  uint64_t rpaths_offset;

  uint64_t custom_sections_offset;
  uint32_t custom_section_count;
  uint32_t reserved2;

  uint64_t native_tls_syms_offset;
  uint32_t native_tls_sym_count;
  uint32_t reserved3;

  uint32_t base_dir_str_off;      // Relative root (e.g. out/LlvmVm)
  uint32_t entry_sym_str_off;     // Default "main"
};

struct ManifestModuleEntry {
  uint32_t module_id;             // Dense index [0..module_count)
  uint32_t canonical_id_str_off;  // Stable canonical module ID (e.g. "obj/foo/bar.o#0")
  uint32_t file_path_str_off;     // Path to .o/.bc/.ll/.a/.rlib
  uint32_t member_name_str_off;   // Archive member name if kModFlagIsArchiveMember (else 0)
  uint64_t member_offset;         // Byte offset within .a/.rlib (0 for standalone/thin-ar)
  uint64_t member_size;           // Byte size within .a/.rlib (0 = whole file)
  uint32_t sub_module_index;      // Index in llvm::getBitcodeModuleList() (0 or 1 for split-LTO)
  uint8_t kind;                   // ManifestModuleKind
  uint8_t reserved[3];
  uint32_t flags;                 // ManifestModuleFlags
  uint32_t link_order;            // Deterministic order from linker command
  uint8_t content_sha256[32];     // SHA256 of raw member/file bytes
};

struct ManifestSymbolEntry {
  uint64_t name_hash;             // xxhash64(name); 0 = empty bucket (hash 0 remapped to 1)
  uint32_t name_str_off;          // Offset into string table
  uint32_t module_id;             // Winning defining ModuleId
  uint16_t flags;                 // ManifestSymbolFlags
  uint8_t linkage;                // LinkageKind
  uint8_t kind;                   // SymbolKind
};

struct ManifestCtorEntry {
  uint32_t priority;              // ELF/LLVM ctor priority (default 65535)
  uint32_t link_order;            // Tie-breaker
  uint32_t module_id;
  uint32_t reserved;
};

struct ManifestCustomSectionEntry {
  uint32_t section_name_str_off;  // Section name (without __start_/__stop_ prefix)
  uint32_t module_id;
};

struct ManifestStrEntry {
  uint32_t str_off;
  uint32_t flags;
};

#pragma pack(pop)

static_assert(sizeof(ManifestSymbolEntry) == 20, "ManifestSymbolEntry must remain packed");

}  // namespace llvmvm::index
