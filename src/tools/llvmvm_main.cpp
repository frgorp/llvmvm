// `llvmvm` CLI & auto-discovering `chrome-vm` launcher.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits.h>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "llvmvm/vm/vm.h"

namespace {

std::string getSelfExePath() {
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return {};
  buf[n] = '\0';
  std::string path(buf);
  constexpr std::string_view kDeletedSuffix = " (deleted)";
  if (path.ends_with(kDeletedSuffix)) {
    path.erase(path.size() - kDeletedSuffix.size());
  }
  return path;
}

void printUsage(const char* prog) {
  std::cerr
      << "Usage:\n"
      << "  " << prog << " run [options] <manifest.llvmvm.manifest | inputs...> [-- guest_args...]\n"
      << "  " << prog << " version | --help\n"
      << "\nAuto-discovering Launcher Mode:\n"
      << "  If <self_exe>.llvmvm.manifest exists next to this binary (e.g. out/LlvmVm/chrome-vm),\n"
      << "  all arguments are passed directly to the guest and role/session are auto-detected.\n"
      << "\nOptions:\n"
      << "  --manifest <path>           Load pre-built binary *.llvmvm.manifest\n"
      << "  --tier=<0|1|auto>           Execution tier (default: 1)\n"
      << "  --tier0-threshold=<N>       Hotness call count for --tier=auto (default: 100)\n"
      << "  --interpret=<regex>         Force matching symbols into Tier 0 interpreter\n"
      << "  --trace-ir=<regex>          Trace IR instructions for matching Tier 0 functions\n"
      << "  --no-jit-fallback           Disallow Tier 1 fallback for inline asm in Tier 0\n"
      << "  --cache-dir=<dir>           Persistent disk object cache directory\n"
      << "  --no-cache                  Disable persistent disk object cache\n"
      << "  --threads=<N> / -j <N>      Parallel JIT compile threads (0 = auto)\n"
      << "  --opt=<0|1|2|3>             CodeGen optimization level (default: 1)\n"
      << "  --session=<id>              Hotswap session ID (propagated via LLVMVM_SESSION)\n"
      << "  --control-dir=<dir>         Base directory for Unix control sockets\n"
      << "  --no-control                Disable Unix socket control server\n"
      << "  --reclaim=<pinned|stack-scan> Retired generation reclamation policy\n"
      << "  --virtual-exe=<path>        Virtual path returned by readlink(\"/proc/self/exe\")\n"
      << "  --entry=<symbol>            Guest entry symbol (default: main)\n"
      << "  --role=<role>               Process role (standalone|browser|renderer|gpu|utility|zygote)\n"
      << "  -l<lib> / --lib=<lib>       Additional external shared library\n"
      << "  --rpath=<dir>               Additional RPATH directory for external .so loading\n"
      << "  --interpose-malloc          Allow guest malloc/free interposition (default: off)\n"
      << "  --no-gtest-ctor-prune       Disable selective test-ctor pruning for --gtest_filter/subprocesses\n"
      << "  -v / --verbose              Enable verbose diagnostic output\n";
}

bool parseTierPolicy(std::string_view val, llvmvm::TierPolicy& out) {
  if (val == "0" || val == "interp" || val == "tier0") {
    out = llvmvm::TierPolicy::Tier0Only;
    return true;
  }
  if (val == "1" || val == "jit" || val == "tier1") {
    out = llvmvm::TierPolicy::Tier1Only;
    return true;
  }
  if (val == "auto") {
    out = llvmvm::TierPolicy::Auto;
    return true;
  }
  return false;
}

bool parseRole(std::string_view val, llvmvm::ProcessRole& out) {
  if (val == "standalone") { out = llvmvm::ProcessRole::Standalone; return true; }
  if (val == "browser") { out = llvmvm::ProcessRole::Browser; return true; }
  if (val == "renderer") { out = llvmvm::ProcessRole::Renderer; return true; }
  if (val == "gpu" || val == "gpu-process") { out = llvmvm::ProcessRole::Gpu; return true; }
  if (val == "utility") { out = llvmvm::ProcessRole::Utility; return true; }
  if (val == "zygote") { out = llvmvm::ProcessRole::Zygote; return true; }
  return false;
}

void applyEnvOverrides(llvmvm::VMConfig& cfg) {
  if (const char* t = std::getenv("LLVMVM_TIER"); t && *t) {
    parseTierPolicy(t, cfg.tier_policy);
  }
  if (const char* interp = std::getenv("LLVMVM_INTERPRET"); interp && *interp) {
    cfg.interpret_filter_regex = interp;
  }
  if (const char* trace = std::getenv("LLVMVM_TRACE_IR"); trace && *trace) {
    cfg.trace_ir_regex = trace;
  }
  if (const char* nc = std::getenv("LLVMVM_DISABLE_CACHE"); nc && std::string_view(nc) == "1") {
    cfg.enable_object_cache = false;
  }
  if (const char* cd = std::getenv("LLVMVM_CACHE_DIR"); cd && *cd) {
    cfg.object_cache_dir = cd;
  }
  if (const char* ctrl = std::getenv("LLVMVM_DISABLE_CONTROL"); ctrl && std::string_view(ctrl) == "1") {
    cfg.enable_control_server = false;
  }
  if (const char* v = std::getenv("LLVMVM_VERBOSE"); v && std::string_view(v) == "1") {
    cfg.verbose = true;
  }
  if (const char* rec = std::getenv("LLVMVM_RECLAIM"); rec && *rec) {
    if (std::string_view(rec) == "stack-scan") {
      cfg.reclaim_mode = llvmvm::ReclaimMode::StackScan;
    }
  }
  if (const char* thr = std::getenv("LLVMVM_COMPILE_THREADS"); thr && *thr) {
    cfg.compile_threads = static_cast<uint32_t>(std::strtoul(thr, nullptr, 10));
  }
}

}  // namespace

int main(int argc, char** argv) {
  const std::string self_exe = getSelfExePath();
  const std::string auto_manifest = self_exe.empty() ? "" : (self_exe + ".llvmvm.manifest");

  const bool first_is_cli_cmd =
      argc >= 2 && (std::string_view(argv[1]) == "run" ||
                    std::string_view(argv[1]) == "version" ||
                    std::string_view(argv[1]) == "--help" ||
                    std::string_view(argv[1]) == "-h");

  llvmvm::VMConfig cfg;
  applyEnvOverrides(cfg);

  // Auto-discovering launcher mode (e.g. out/LlvmVm/chrome-vm + chrome-vm.llvmvm.manifest).
  if (!auto_manifest.empty() && !first_is_cli_cmd &&
      std::filesystem::exists(auto_manifest)) {
    cfg.manifest_path = auto_manifest;
    cfg.virtual_exe_path = self_exe;
    cfg.guest_argv.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      cfg.guest_argv.emplace_back(argv[i]);
    }
    cfg.role = llvmvm::detectProcessRole(cfg.guest_argv, /*is_chrome_launcher=*/true);

    llvmvm::LLVMVM vm(std::move(cfg));
    auto res = vm.runMain(argc, argv);
    if (!res.ok()) {
      std::cerr << "[llvmvm] fatal: " << res.error().message << "\n";
      return 127;
    }
    const int rc = res.value();
    vm.shutdown();
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
    _exit(rc);
  }

  // Standard CLI mode.
  if (argc < 2 || std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h") {
    printUsage(argv[0]);
    return (argc < 2) ? 1 : 0;
  }
  if (std::string_view(argv[1]) == "version") {
    std::cout << "llvmvm 0.1.0 (LLVM 23 / x86_64)\n";
    return 0;
  }

  int arg_start = 1;
  if (std::string_view(argv[1]) == "run") {
    arg_start = 2;
  }

  bool role_explicit = false;
  std::vector<std::string> forwarded_guest_args;
  bool seen_double_dash = false;

  for (int i = arg_start; i < argc; ++i) {
    std::string_view arg(argv[i]);
    if (seen_double_dash) {
      forwarded_guest_args.emplace_back(arg);
      continue;
    }
    if (arg == "--") {
      seen_double_dash = true;
      continue;
    }

    auto requireVal = [&](std::string_view flag, std::string_view& out_val) -> bool {
      if (i + 1 >= argc) {
        std::cerr << "[llvmvm] error: missing value for " << flag << "\n";
        return false;
      }
      out_val = argv[++i];
      return true;
    };

    if (arg == "--manifest") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.manifest_path = std::string(v);
    } else if (arg.starts_with("--manifest=")) {
      cfg.manifest_path = std::string(arg.substr(11));
    } else if (arg == "--tier") {
      std::string_view v;
      if (!requireVal(arg, v) || !parseTierPolicy(v, cfg.tier_policy)) {
        std::cerr << "[llvmvm] invalid --tier value\n";
        return 2;
      }
    } else if (arg.starts_with("--tier=")) {
      if (!parseTierPolicy(arg.substr(7), cfg.tier_policy)) {
        std::cerr << "[llvmvm] invalid --tier value\n";
        return 2;
      }
    } else if (arg.starts_with("--tier0-threshold=")) {
      cfg.tier0_hot_threshold = static_cast<uint32_t>(std::strtoul(std::string(arg.substr(18)).c_str(), nullptr, 10));
    } else if (arg == "--tier0-threshold") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.tier0_hot_threshold = static_cast<uint32_t>(std::strtoul(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--interpret=")) {
      cfg.interpret_filter_regex = std::string(arg.substr(12));
    } else if (arg == "--interpret") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.interpret_filter_regex = std::string(v);
    } else if (arg.starts_with("--trace-ir=")) {
      cfg.trace_ir_regex = std::string(arg.substr(11));
    } else if (arg == "--trace-ir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.trace_ir_regex = std::string(v);
    } else if (arg == "--no-jit-fallback") {
      cfg.allow_jit_fallback_from_tier0 = false;
    } else if (arg.starts_with("--cache-dir=")) {
      cfg.object_cache_dir = std::string(arg.substr(12));
    } else if (arg == "--cache-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.object_cache_dir = std::string(v);
    } else if (arg == "--no-cache") {
      cfg.enable_object_cache = false;
    } else if (arg == "-j" || arg == "--threads") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.compile_threads = static_cast<uint32_t>(std::strtoul(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--threads=")) {
      cfg.compile_threads = static_cast<uint32_t>(std::strtoul(std::string(arg.substr(10)).c_str(), nullptr, 10));
    } else if (arg.starts_with("--opt=")) {
      cfg.codegen_opt_level = static_cast<uint8_t>(std::strtoul(std::string(arg.substr(6)).c_str(), nullptr, 10));
    } else if (arg.starts_with("--session=")) {
      cfg.session_id = std::string(arg.substr(10));
    } else if (arg == "--session") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.session_id = std::string(v);
    } else if (arg.starts_with("--control-dir=")) {
      cfg.control_dir = std::string(arg.substr(14));
    } else if (arg == "--control-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.control_dir = std::string(v);
    } else if (arg == "--no-control") {
      cfg.enable_control_server = false;
    } else if (arg.starts_with("--reclaim=")) {
      auto mode = arg.substr(10);
      if (mode == "pinned") cfg.reclaim_mode = llvmvm::ReclaimMode::Pinned;
      else if (mode == "stack-scan") cfg.reclaim_mode = llvmvm::ReclaimMode::StackScan;
      else { std::cerr << "[llvmvm] invalid --reclaim mode\n"; return 2; }
    } else if (arg.starts_with("--virtual-exe=")) {
      cfg.virtual_exe_path = std::string(arg.substr(14));
    } else if (arg == "--virtual-exe") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.virtual_exe_path = std::string(v);
    } else if (arg.starts_with("--entry=")) {
      cfg.entry_symbol = std::string(arg.substr(8));
    } else if (arg == "--entry") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.entry_symbol = std::string(v);
    } else if (arg.starts_with("--role=")) {
      if (!parseRole(arg.substr(7), cfg.role)) {
        std::cerr << "[llvmvm] invalid --role value\n";
        return 2;
      }
      role_explicit = true;
    } else if (arg == "--role") {
      std::string_view v;
      if (!requireVal(arg, v) || !parseRole(v, cfg.role)) {
        std::cerr << "[llvmvm] invalid --role value\n";
        return 2;
      }
      role_explicit = true;
    } else if (arg.starts_with("-l") && arg.size() > 2) {
      cfg.external_libs.emplace_back(arg.substr(2));
    } else if (arg.starts_with("--lib=")) {
      cfg.external_libs.emplace_back(arg.substr(6));
    } else if (arg == "--lib") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.external_libs.emplace_back(v);
    } else if (arg.starts_with("--rpath=")) {
      cfg.rpaths.emplace_back(arg.substr(8));
    } else if (arg == "--rpath") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.rpaths.emplace_back(v);
    } else if (arg == "--interpose-malloc") {
      cfg.interpose_malloc = true;
    } else if (arg == "--no-gtest-ctor-prune") {
      setenv("LLVMVM_NO_GTEST_CTOR_PRUNE", "1", 1);
    } else if (arg == "-v" || arg == "--verbose") {
      cfg.verbose = true;
    } else if (arg.starts_with("-")) {
      std::cerr << "[llvmvm] unknown option: " << arg << "\n";
      return 2;
    } else if (arg.ends_with(".llvmvm.manifest") && cfg.manifest_path.empty()) {
      cfg.manifest_path = std::string(arg);
    } else {
      cfg.input_files.emplace_back(arg);
    }
  }

  if (cfg.manifest_path.empty() && cfg.input_files.empty()) {
    std::cerr << "[llvmvm] error: specify a manifest or at least one input file\n";
    printUsage(argv[0]);
    return 2;
  }

  // Construct guest argv[0..]: argv[0] is virtual_exe_path (or manifest/first input).
  std::string guest_argv0 = !cfg.virtual_exe_path.empty()
                                ? cfg.virtual_exe_path
                                : (!cfg.manifest_path.empty() ? cfg.manifest_path
                                                              : cfg.input_files.front());
  cfg.guest_argv.push_back(guest_argv0);
  for (auto& a : forwarded_guest_args) {
    cfg.guest_argv.push_back(std::move(a));
  }
  if (!role_explicit) {
    cfg.role = llvmvm::detectProcessRole(cfg.guest_argv, false);
  }

  llvmvm::LLVMVM vm(std::move(cfg));
  auto res = vm.runMain(argc, argv);
  if (!res.ok()) {
    std::cerr << "[llvmvm] error: " << res.error().message << "\n";
    return 127;
  }
  return res.value();
}
