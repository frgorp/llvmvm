#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm::index {

struct IndexOptions {
  std::string output_manifest_path;
  std::string base_dir;                  // Working directory for relative paths (e.g. out/LlvmVm)
  std::string entry_symbol = "main";
  uint32_t threads = 0;                  // 0 = std::thread::hardware_concurrency()
  bool compute_reachability = true;      // Perform ld.lld-style archive/--start-lib reachability BFS
  bool include_all_direct_objects = true;
  bool incremental = false;              // Reuse & update <output>.scancache sidecar
  bool no_cache = false;                 // Force full rescan (overrides incremental)
  std::string scan_cache_path;           // Optional override (default: <output>.scancache)
  bool verbose = false;
};

struct IndexStats {
  uint64_t total_input_files = 0;
  uint64_t bitcode_modules = 0;
  uint64_t split_lto_submodules = 0;
  uint64_t native_elf_objects = 0;
  uint64_t archive_members_scanned = 0;
  uint64_t rlib_members_scanned = 0;
  uint64_t rlib_rmeta_skipped = 0;
  uint64_t active_modules = 0;
  uint64_t defined_symbols = 0;
  uint64_t ctor_modules = 0;
  uint64_t external_libs = 0;
  uint64_t custom_section_refs = 0;
  uint64_t cache_hits = 0;
  uint64_t cache_misses = 0;
  double elapsed_seconds = 0.0;
};

// Represents a single linker input item preserving --start-lib/--end-lib & --whole-archive semantics.
struct LinkerInputItem {
  std::string path;
  bool is_lazy_lib = false;        // Inside --start-lib ... --end-lib, or .a / .rlib
  bool is_whole_archive = false;   // Inside --whole-archive ... --no-whole-archive
  uint32_t group_id = 0;           // Non-zero if inside --start-group ... --end-group
};

class ManifestIndexer {
 public:
  explicit ManifestIndexer(IndexOptions opts);
  ~ManifestIndexer();

  // Adds a direct object, bitcode, archive, or .rlib input.
  void addInput(LinkerInputItem item);

  // Adds an external shared library (-l<name> or explicit path/to/libfoo.so) and search paths.
  void addExternalLib(std::string lib);
  void addLibSearchPath(std::string dir);
  void addRPath(std::string rpath);

  // Parses a linker response file (@chrome.rsp) or ld/clang++ link command line.
  // Handles: -Wl,--start-lib/--end-lib, --start-group/--end-group, --whole-archive,
  // -l<lib>, -L<dir>, -Wl,-rpath=<dir>, @nested.rsp, .o/.bc/.ll/.a/.rlib/.so.
  Error parseLinkerArgs(const std::vector<std::string>& args,
                        const std::string& working_dir);
  Error parseResponseFile(const std::string& rsp_path,
                          const std::string& working_dir);

  // Parses Chromium's Ninja build graph (e.g. out/LlvmVm + target "chrome" or "base_unittests"):
  // - Follows `subninja` directives and `phony` target aliases (e.g. chrome -> phony/chrome/chrome -> ./chrome)
  // - Reads inputs (${in}), ${solibs}, ${libs}, ${rlibs}, ${ldflags} directly from the Ninja edge
  //   (does NOT depend on transient .rsp files that Ninja may delete after linking)
  // - Treats static archives inside ${libs} (e.g. libclang_rt.builtins.a) as archive inputs
  // - Iterates GNU thin archives (`llvm-ar -T -S`, which have NO `/` symbol table!) via member paths directly
  // - Inside Rust `.rlib` archives, MUST skip `lib.rmeta` / `*.rmeta` by member name (it starts with `\x7fELF`!)
  Error parseNinjaTarget(const std::string& ninja_out_dir,
                         const std::string& target_name);

  // Executes parallel IRSymtab/ELF scanning, symbol/COMDAT resolution, reachability closure,
  // and atomically writes the binary *.llvmvm.manifest file.
  Result<IndexStats> buildManifest();

 private:
  IndexOptions opts_;
  std::vector<LinkerInputItem> inputs_;
  std::vector<std::string> external_libs_;
  std::vector<std::string> lib_search_paths_;
  std::vector<std::string> rpaths_;
  std::vector<std::string> forced_undefined_syms_;
};

}  // namespace llvmvm::index
