#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "llvmvm/core/logging.h"
#include "llvmvm/index/indexer.h"
#include "llvmvm/index/manifest_reader.h"

namespace {

void printUsage(const char* argv0) {
  std::cerr
      << "Usage:\n"
      << "  " << argv0 << " [options] -o <out.llvmvm.manifest> <inputs...>\n"
      << "  " << argv0 << " --ninja-dir <out/dir> --target <name> -o <out.llvmvm.manifest>\n"
      << "  " << argv0 << " --inspect <file.llvmvm.manifest> [--lookup <sym>]...\n\n"
      << "Build options:\n"
      << "  -o, --output <path>       Output binary manifest path\n"
      << "  --ninja-dir <dir>         Chromium Ninja output directory (e.g. out/LlvmVm)\n"
      << "  --target <name>           Ninja target name (e.g. base_unittests, chrome)\n"
      << "  --rsp <path>              Parse linker response file (@file also accepted)\n"
      << "  --base-dir <dir>          Base working directory for relative paths\n"
      << "  --entry <sym>             Entry root symbol (default: main)\n"
      << "  --no-reachability         Disable archive reachability BFS (index all inputs)\n"
      << "  --incremental             Reuse/update <output>.scancache for unchanged inputs\n"
      << "  --no-cache                Disable scan cache (overrides --incremental)\n"
      << "  --scan-cache <path>       Custom path for incremental scan cache sidecar\n"
      << "  -j, --threads <N>         Worker threads (default: all logical CPUs)\n"
      << "  -l<lib>, -L<dir>, -Wl,... Standard linker flags\n"
      << "  -v, --verbose             Enable verbose logging\n\n"
      << "Inspect options:\n"
      << "  --inspect <manifest>      Open an existing manifest via mmap ManifestReader\n"
      << "  --lookup <symbol>         Look up a symbol in the manifest (repeatable)\n"
      << "  --list-libs               Print external shared libraries & rpaths\n"
      << "  --list-ctors              Print first 30 priority-sorted ctor entries\n"
      << "  --list-custom-sections    Print custom sections\n"
      << "  --list-native-tls         Print native ELF STT_TLS symbols\n";
}

const char* modKindStr(llvmvm::index::ManifestModuleKind k) {
  switch (k) {
    case llvmvm::index::ManifestModuleKind::Bitcode:         return "Bitcode";
    case llvmvm::index::ManifestModuleKind::NativeElf:       return "NativeElf";
    case llvmvm::index::ManifestModuleKind::EmbeddedBitcode: return "EmbeddedBitcode";
  }
  return "Unknown";
}

const char* linkageStr(llvmvm::LinkageKind l) {
  switch (l) {
    case llvmvm::LinkageKind::External:    return "External";
    case llvmvm::LinkageKind::Weak:        return "Weak";
    case llvmvm::LinkageKind::LinkOnceODR: return "LinkOnceODR";
    case llvmvm::LinkageKind::WeakODR:     return "WeakODR";
    case llvmvm::LinkageKind::Common:      return "Common";
    case llvmvm::LinkageKind::Internal:    return "Internal";
    case llvmvm::LinkageKind::Private:     return "Private";
  }
  return "Unknown";
}

int runInspect(const std::string& path,
               const std::vector<std::string>& lookups,
               bool list_libs,
               bool list_ctors,
               bool list_custom_secs,
               bool list_native_tls) {
  llvmvm::index::ManifestReader reader;
  if (auto err = reader.open(path); err) {
    std::cerr << "Error opening manifest '" << path << "': " << err.message << "\n";
    return 1;
  }

  auto ctors = reader.getConstructors();
  auto libs = reader.getExternalLibs();
  auto rpaths = reader.getRPaths();
  auto csecs = reader.getCustomSectionNames();
  auto ntls = reader.getNativeTlsSymbols();

  std::cout << "Manifest: " << path << "\n"
            << "  base_dir:        " << reader.baseDir() << "\n"
            << "  entry_symbol:    " << reader.entrySymbol() << "\n"
            << "  modules:         " << reader.moduleCount() << "\n"
            << "  symbols:         " << reader.symbolCount() << "\n"
            << "  ctor_entries:    " << ctors.size() << "\n"
            << "  external_libs:   " << libs.size() << "\n"
            << "  rpaths:          " << rpaths.size() << "\n"
            << "  custom_sections: " << csecs.size() << "\n"
            << "  native_tls_syms: " << ntls.size() << "\n";

  if (list_libs) {
    std::cout << "\nExternal libs:\n";
    for (const auto& l : libs) std::cout << "  " << l << "\n";
    std::cout << "RPaths:\n";
    for (const auto& r : rpaths) std::cout << "  " << r << "\n";
  }
  if (list_ctors) {
    std::cout << "\nConstructors (first 30):\n";
    size_t lim = std::min<size_t>(30, ctors.size());
    for (size_t i = 0; i < lim; ++i) {
      auto mod = reader.getModule(ctors[i].module_id);
      std::cout << "  prio=" << ctors[i].priority
                << " order=" << ctors[i].link_order
                << " mod=" << ctors[i].module_id
                << " (" << (mod ? mod->canonical_id : "?") << ")\n";
    }
  }
  if (list_custom_secs) {
    std::cout << "\nCustom sections:\n";
    for (const auto& s : csecs) {
      auto mods = reader.getCustomSectionModules(s);
      std::cout << "  " << s << " (" << mods.size() << " modules)\n";
    }
  }
  if (list_native_tls) {
    std::cout << "\nNative ELF STT_TLS symbols:\n";
    for (const auto& s : ntls) std::cout << "  " << s << "\n";
  }

  bool any_missing = false;
  for (const auto& sym : lookups) {
    auto res = reader.lookupSymbol(sym);
    if (!res) {
      std::cout << "LOOKUP " << sym << " -> NOT FOUND\n";
      any_missing = true;
    } else {
      auto mod = reader.getModule(res->module_id);
      std::cout << "LOOKUP " << sym << " -> FOUND"
                << " mod_id=" << res->module_id
                << " linkage=" << linkageStr(res->linkage)
                << " flags=0x" << std::hex << res->flags << std::dec;
      if (mod) {
        std::cout << " kind=" << modKindStr(mod->kind)
                  << " canonical=" << mod->canonical_id
                  << " file=" << mod->file_path;
        if (!mod->member_name.empty()) {
          std::cout << " member=" << mod->member_name
                    << " off=" << mod->member_offset
                    << " sz=" << mod->member_size;
        }
      }
      std::cout << "\n";
    }
  }
  return any_missing ? 2 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc <= 1) {
    printUsage(argv[0]);
    return 1;
  }

  llvmvm::index::IndexOptions opts;
  std::string ninja_dir;
  std::string ninja_target;
  std::string inspect_path;
  std::vector<std::string> lookups;
  std::vector<std::string> rsp_files;
  std::vector<std::string> linker_args;
  bool list_libs = false;
  bool list_ctors = false;
  bool list_custom_secs = false;
  bool list_native_tls = false;

  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      printUsage(argv[0]);
      return 0;
    } else if ((arg == "-o" || arg == "--output") && i + 1 < argc) {
      opts.output_manifest_path = argv[++i];
    } else if (arg == "--ninja-dir" && i + 1 < argc) {
      ninja_dir = argv[++i];
    } else if (arg == "--target" && i + 1 < argc) {
      ninja_target = argv[++i];
    } else if (arg == "--rsp" && i + 1 < argc) {
      rsp_files.push_back(argv[++i]);
    } else if (arg == "--base-dir" && i + 1 < argc) {
      opts.base_dir = argv[++i];
    } else if (arg == "--entry" && i + 1 < argc) {
      opts.entry_symbol = argv[++i];
    } else if (arg == "--no-reachability") {
      opts.compute_reachability = false;
    } else if (arg == "--incremental") {
      opts.incremental = true;
    } else if (arg == "--no-cache") {
      opts.no_cache = true;
      opts.incremental = false;
    } else if (arg == "--scan-cache" && i + 1 < argc) {
      opts.scan_cache_path = argv[++i];
    } else if ((arg == "-j" || arg == "--threads") && i + 1 < argc) {
      opts.threads = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
    } else if (arg == "-v" || arg == "--verbose") {
      opts.verbose = true;
      llvmvm::setLogLevel(llvmvm::LogLevel::Info);
    } else if (arg == "--inspect" && i + 1 < argc) {
      inspect_path = argv[++i];
    } else if (arg == "--lookup" && i + 1 < argc) {
      lookups.push_back(argv[++i]);
    } else if (arg == "--list-libs") {
      list_libs = true;
    } else if (arg == "--list-ctors") {
      list_ctors = true;
    } else if (arg == "--list-custom-sections") {
      list_custom_secs = true;
    } else if (arg == "--list-native-tls") {
      list_native_tls = true;
    } else {
      linker_args.push_back(std::move(arg));
    }
  }

  if (!inspect_path.empty()) {
    return runInspect(inspect_path, lookups, list_libs, list_ctors, list_custom_secs,
                      list_native_tls);
  }

  if (opts.output_manifest_path.empty()) {
    std::cerr << "Error: -o / --output <manifest_path> is required\n";
    return 1;
  }

  llvmvm::index::ManifestIndexer indexer(opts);

  if (!ninja_dir.empty() || !ninja_target.empty()) {
    if (ninja_dir.empty() || ninja_target.empty()) {
      std::cerr << "Error: --ninja-dir and --target must be provided together\n";
      return 1;
    }
    if (auto err = indexer.parseNinjaTarget(ninja_dir, ninja_target); err) {
      std::cerr << "Error parsing Ninja target: " << err.message << "\n";
      return 1;
    }
  }

  const std::string work_dir = opts.base_dir.empty() ? "." : opts.base_dir;
  for (const auto& rsp : rsp_files) {
    if (auto err = indexer.parseResponseFile(rsp, work_dir); err) {
      std::cerr << "Error parsing response file '" << rsp << "': " << err.message << "\n";
      return 1;
    }
  }
  if (!linker_args.empty()) {
    if (auto err = indexer.parseLinkerArgs(linker_args, work_dir); err) {
      std::cerr << "Error parsing linker arguments: " << err.message << "\n";
      return 1;
    }
  }

  auto stats_res = indexer.buildManifest();
  if (!stats_res) {
    std::cerr << "Error building manifest: " << stats_res.error().message << "\n";
    return 1;
  }

  const auto& st = stats_res.value();
  std::cout << "Built manifest: " << opts.output_manifest_path << "\n"
            << "  elapsed:              " << std::fixed << std::setprecision(3)
            << st.elapsed_seconds << " s\n"
            << "  total_input_files:    " << st.total_input_files << "\n"
            << "  bitcode_modules:      " << st.bitcode_modules << "\n"
            << "  split_lto_submodules: " << st.split_lto_submodules << "\n"
            << "  native_elf_objects:   " << st.native_elf_objects << "\n"
            << "  archive_members:      " << st.archive_members_scanned << "\n"
            << "  rlib_members:         " << st.rlib_members_scanned << "\n"
            << "  rlib_rmeta_skipped:   " << st.rlib_rmeta_skipped << "\n"
            << "  active_modules:       " << st.active_modules << "\n"
            << "  defined_symbols:      " << st.defined_symbols << "\n"
            << "  ctor_modules:         " << st.ctor_modules << "\n"
            << "  external_libs:        " << st.external_libs << "\n"
            << "  custom_section_refs:  " << st.custom_section_refs << "\n";
  if (opts.incremental && !opts.no_cache) {
    std::cout << "  cache_hits:           " << st.cache_hits << "\n"
              << "  cache_misses:         " << st.cache_misses << "\n";
  }

  // If --lookup was also passed during build, immediately verify via ManifestReader!
  if (!lookups.empty()) {
    return runInspect(opts.output_manifest_path, lookups, false, false, false, false);
  }
  return 0;
}
