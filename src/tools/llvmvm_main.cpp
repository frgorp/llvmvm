// `llvmvm` CLI, pre-main() test zygote server, & auto-discovering launcher.
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <limits.h>
#include <string>
#include <string_view>
#include <type_traits>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "llvmvm/jit/jit_engine.h"
#include "llvmvm/vm/test_zygote.h"
#include "llvmvm/vm/vm.h"
#include "llvmvm/vm/zygote_fd_util.h"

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
      << "  " << prog << " zygote --manifest <m> --socket <sock> [--warmset <ws>]\n"
      << "             [--extra-warmset <ws> ...] [--warmset-dir <dir> ...]\n"
      << "             [--overlay-dir <dir>] [--virtual-exe <p>] [--parent-pid <pid>]\n"
      << "             [--idle-timeout <sec>] [--exit-on-stale] [--hotswap-on-stale]\n"
      << "             [--checkpoint-after-ctors] [--auto-grow-warmset]\n"
      << "             [--auto-grow-min-modules=<N>] [--control] [--share-subproc-zygote]\n"
      << "             [--learn-descendants] [--save-warmset <ws>]\n"
      << "             [--exclude-dirty <path>] [--preload-threads <N>]\n"
      << "             [--session <id>] [--control-dir <dir>] [vm_options...]\n"
      << "             --save-warmset persists the full warmset whenever learning adds modules.\n"
      << "  " << prog << " prewarm-cache [--opt=<1|2>] <manifest> [--warmset <ws> ...]\n"
      << "             [--warmset-dir <dir> ...] [--overlay-dir <dir>] [--cache-dir <dir>]\n"
      << "             [-j <N>] [--limit <N>]\n"
      << "             Compile modules into the object cache ahead of time. --opt=2 (default)\n"
      << "             adds the link-time optimizations missing from ThinLTO bitcode.\n"
      << "  " << prog << " version | --help\n"
      << "\nAuto-discovering Launcher Mode:\n"
      << "  If <self_exe>.llvmvm.manifest exists next to this binary (e.g. out/LlvmVm/chrome-vm),\n"
      << "  all arguments are passed directly to the guest and role/session are auto-detected.\n"
      << "  Set LLVMVM_TEST_ZYGOTE=0 to disable automatic test zygote spawning/connection,\n"
      << "  LLVMVM_SUBPROC_ZYGOTE=0 to disable child subprocess zygote delegation,\n"
      << "  LLVMVM_SUBPROC_ZYGOTE_SOCK=<sock> to delegate eligible --type=<role> subprocesses,\n"
      << "  LLVMVM_OBJ_OVERLAY_DIR=<dir> to overlay compiled .o files before manifest baseDir,\n"
      << "  LLVMVM_PRELOAD_WARMSET=<path> / LLVMVM_PRELOAD_WARMSET_DIR=<dir> for direct parallel boot,\n"
      << "  LLVMVM_WARMSET_PATH=<path> / LLVMVM_WARMSET_DIR=<dir> to override warmset loading,\n"
      << "  LLVMVM_RECORD_WARMSET=<path> or LLVMVM_RECORD_WARMSET_DIR=<dir> to record warmsets.\n"
      << "\nOptions:\n"
      << "  --manifest <path>           Load pre-built binary *.llvmvm.manifest\n"
      << "  --tier=<0|1|auto>           Execution tier (default: 1)\n"
      << "  --tier0-threshold=<N>       Hotness call count for --tier=auto (default: 100)\n"
      << "  --interpret=<regex>         Force matching symbols into Tier 0 interpreter\n"
      << "  --trace-ir=<regex>          Trace IR instructions for matching Tier 0 functions\n"
      << "  --no-jit-fallback           Disallow Tier 1 fallback for inline asm in Tier 0\n"
      << "  --cache-dir=<dir>           Persistent disk object cache directory\n"
      << "  --overlay-dir=<dir>         Isolated object overlay directory (also LLVMVM_OBJ_OVERLAY_DIR)\n"
      << "  --warmset=<path>            Preload warmset in parallel before main() (also LLVMVM_PRELOAD_WARMSET)\n"
      << "  --warmset-dir=<dir>         Preload all *.warmset in dir before main() (also LLVMVM_PRELOAD_WARMSET_DIR)\n"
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
      << "  --no-crash-symbolizer       Don't print symbolized JIT backtraces on fatal signals\n"
      << "                              (also LLVMVM_NO_CRASH_SYMBOLIZER=1)\n"
      << "  --perf-map                  Write /tmp/perf-<pid>.map for perf (also LLVMVM_PERF_MAP=1)\n"
      << "  --gdb-jit                   Expose JIT code to gdb/lldb; slow and memory-hungry for large\n"
      << "                              programs (also LLVMVM_GDB_JIT=1)\n"
      << "  --no-hugepages              Don't back JIT code with 2 MiB pages (also LLVMVM_HUGEPAGES=0)\n"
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
  if (const char* ov = std::getenv("LLVMVM_OBJ_OVERLAY_DIR"); ov && *ov) {
    cfg.obj_overlay_dir = ov;
  }
  auto appendColonPaths = [](const char* env_val, std::vector<std::string>& out) {
    if (!env_val || !*env_val) return;
    std::string_view sv(env_val);
    size_t pos = 0;
    while (pos <= sv.size()) {
      size_t next = sv.find(':', pos);
      std::string_view part =
          (next == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, next - pos);
      if (!part.empty()) out.emplace_back(part);
      if (next == std::string_view::npos) break;
      pos = next + 1;
    }
  };
  appendColonPaths(std::getenv("LLVMVM_PRELOAD_WARMSET"), cfg.preload_warmset_paths);
  appendColonPaths(std::getenv("LLVMVM_PRELOAD_WARMSET_DIR"), cfg.preload_warmset_dirs);
  if (const char* ctrl = std::getenv("LLVMVM_DISABLE_CONTROL"); ctrl && std::string_view(ctrl) == "1") {
    cfg.enable_control_server = false;
  }
  if (const char* v = std::getenv("LLVMVM_VERBOSE"); v && std::string_view(v) == "1") {
    cfg.verbose = true;
  }
  const auto envFlag = [](const char* name) {
    const char* v = std::getenv(name);
    return v && std::string_view(v) == "1";
  };
  if (envFlag("LLVMVM_NO_CRASH_SYMBOLIZER")) cfg.enable_crash_symbolizer = false;
  if (envFlag("LLVMVM_PERF_MAP")) cfg.enable_perf_map = true;
  if (envFlag("LLVMVM_GDB_JIT")) cfg.enable_gdb_jit = true;
  if (const char* hp = std::getenv("LLVMVM_HUGEPAGES"); hp && std::string_view(hp) == "0") {
    cfg.enable_hugepages = false;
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

void preloadDirectWarmsetsIfConfigured(llvmvm::LLVMVM& vm,
                                       const std::vector<std::string>& paths,
                                       const std::vector<std::string>& dirs,
                                       bool verbose) {
  if (paths.empty() && dirs.empty()) return;
  std::vector<std::string> files;
  std::error_code ec;
  for (const auto& p : paths) {
    if (!p.empty() && std::filesystem::exists(p, ec)) {
      if (std::filesystem::is_directory(p, ec)) {
        auto dir_files = llvmvm::listWarmsetFilesInDir(p);
        files.insert(files.end(), dir_files.begin(), dir_files.end());
      } else {
        files.push_back(p);
      }
    }
  }
  for (const auto& d : dirs) {
    auto dir_files = llvmvm::listWarmsetFilesInDir(d);
    files.insert(files.end(), dir_files.begin(), dir_files.end());
  }
  if (files.empty()) return;
  auto ws_res = vm.preloadWarmsetFiles(files);
  if (!ws_res.ok()) {
    if (verbose) {
      std::cerr << "[llvmvm] warning: direct warmset preload failed: "
                << ws_res.error().message << "\n";
    }
  } else if (verbose) {
    const auto& s = ws_res.value();
    std::cerr << "[llvmvm] direct preloaded warmset (" << files.size()
              << " file(s)): requested=" << s.requested_modules
              << " matched=" << s.matched_modules
              << " materialized=" << s.materialized_modules
              << " linked=" << s.linked_modules
              << " upgraded_slots=" << s.upgraded_slots
              << " elapsed=" << s.elapsed_ms << "ms\n";
  }
}

void terminateAndReapZygote(pid_t& zygote_pid, const std::string& sock_path) {
  if (zygote_pid > 0) {
    (void)kill(zygote_pid, SIGTERM);
    bool exited = false;
    for (int i = 0; i < 50; ++i) {
      int st = 0;
      pid_t r = waitpid(zygote_pid, &st, WNOHANG);
      if (r == zygote_pid || (r < 0 && errno == ECHILD)) {
        exited = true;
        break;
      }
      usleep(20000);
    }
    if (!exited) {
      (void)kill(zygote_pid, SIGKILL);
      int st = 0;
      while (waitpid(zygote_pid, &st, 0) < 0 && errno == EINTR) {}
    }
    zygote_pid = -1;
  }
  if (!sock_path.empty()) {
    unlink(sock_path.c_str());
  }
}

int runZygoteSubcommand(int argc, char** argv, llvmvm::VMConfig base_cfg) {
  llvmvm::TestZygoteServerOptions opts;
  opts.vm_cfg = std::move(base_cfg);
  opts.vm_cfg.enable_control_server = false;
  opts.vm_cfg.role = llvmvm::ProcessRole::Standalone;

  for (int i = 2; i < argc; ++i) {
    std::string_view arg(argv[i]);
    auto requireVal = [&](std::string_view flag, std::string_view& out_val) -> bool {
      if (i + 1 >= argc) {
        std::cerr << "[llvmvm:zygote] error: missing value for " << flag << "\n";
        return false;
      }
      out_val = argv[++i];
      return true;
    };

    if (arg == "-h" || arg == "--help") {
      printUsage(argv[0]);
      return 0;
    } else if (arg == "--manifest") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.manifest_path = std::string(v);
    } else if (arg.starts_with("--manifest=")) {
      opts.vm_cfg.manifest_path = std::string(arg.substr(11));
    } else if (arg == "--socket") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.socket_path = std::string(v);
    } else if (arg.starts_with("--socket=")) {
      opts.socket_path = std::string(arg.substr(9));
    } else if (arg == "--warmset") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.warmset_path = std::string(v);
    } else if (arg.starts_with("--warmset=")) {
      opts.warmset_path = std::string(arg.substr(10));
    } else if (arg == "--save-warmset" || arg.starts_with("--save-warmset=")) {
      std::string_view path;
      if (arg == "--save-warmset") {
        if (!requireVal(arg, path)) return 2;
      } else {
        path = arg.substr(15);
      }
      if (path.empty()) {
        std::cerr << "[llvmvm:zygote] error: --save-warmset requires a path\n";
        return 2;
      }
      opts.save_warmset_path = path;
    } else if (arg == "--extra-warmset") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.extra_warmset_paths.emplace_back(v);
    } else if (arg.starts_with("--extra-warmset=")) {
      opts.extra_warmset_paths.emplace_back(arg.substr(16));
    } else if (arg == "--warmset-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.warmset_dirs.emplace_back(v);
    } else if (arg.starts_with("--warmset-dir=")) {
      opts.warmset_dirs.emplace_back(arg.substr(14));
    } else if (arg == "--overlay-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.obj_overlay_dir = std::string(v);
    } else if (arg.starts_with("--overlay-dir=")) {
      opts.vm_cfg.obj_overlay_dir = std::string(arg.substr(14));
    } else if (arg == "--virtual-exe") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.virtual_exe_path = std::string(v);
    } else if (arg.starts_with("--virtual-exe=")) {
      opts.vm_cfg.virtual_exe_path = std::string(arg.substr(14));
    } else if (arg == "--parent-pid") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.parent_pid = static_cast<pid_t>(std::strtol(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--parent-pid=")) {
      opts.parent_pid = static_cast<pid_t>(
          std::strtol(std::string(arg.substr(13)).c_str(), nullptr, 10));
    } else if (arg == "--idle-timeout") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.idle_timeout_sec = static_cast<int>(std::strtol(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--idle-timeout=")) {
      opts.idle_timeout_sec = static_cast<int>(
          std::strtol(std::string(arg.substr(15)).c_str(), nullptr, 10));
    } else if (arg == "--exit-on-stale") {
      opts.exit_on_stale = true;
    } else if (arg == "--hotswap-on-stale") {
      opts.hotswap_on_stale = true;
    } else if (arg == "--checkpoint-after-ctors") {
      opts.checkpoint_after_ctors = true;
    } else if (arg == "--auto-grow-warmset") {
      opts.auto_grow_warmset = true;
    } else if (arg == "--learn-descendants") {
      opts.learn_descendants = true;
    } else if (arg == "--exclude-dirty") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.exclude_dirty_path = std::string(v);
    } else if (arg.starts_with("--exclude-dirty=")) {
      opts.exclude_dirty_path = std::string(arg.substr(16));
    } else if (arg == "--preload-threads" || arg.starts_with("--preload-threads=")) {
      std::string_view v;
      if (arg == "--preload-threads") {
        if (!requireVal(arg, v)) return 2;
      } else {
        v = arg.substr(18);
      }
      if (v.empty() || !std::all_of(v.begin(), v.end(), [](unsigned char c) {
            return std::isdigit(c) != 0;
          })) {
        std::cerr << "[llvmvm] --preload-threads requires a positive integer\n";
        return 2;
      }
      errno = 0;
      char* end = nullptr;
      unsigned long n = std::strtoul(std::string(v).c_str(), &end, 10);
      if (errno != 0 || !end || *end != '\0' || n == 0 || n > UINT32_MAX) {
        std::cerr << "[llvmvm] --preload-threads requires a positive integer\n";
        return 2;
      }
      opts.vm_cfg.compile_threads = static_cast<uint32_t>(n);
    } else if (arg == "--auto-grow-min-modules") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.auto_grow_min_modules =
          static_cast<size_t>(std::strtoull(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--auto-grow-min-modules=")) {
      opts.auto_grow_min_modules =
          static_cast<size_t>(std::strtoull(std::string(arg.substr(24)).c_str(), nullptr, 10));
    } else if (arg == "--control") {
      opts.enable_control = true;
    } else if (arg == "--share-subproc-zygote") {
      opts.allow_subproc_roles = true;
    } else if (arg == "--session") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.session_id = std::string(v);
    } else if (arg.starts_with("--session=")) {
      opts.vm_cfg.session_id = std::string(arg.substr(10));
    } else if (arg == "--control-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.control_dir = std::string(v);
    } else if (arg.starts_with("--control-dir=")) {
      opts.vm_cfg.control_dir = std::string(arg.substr(14));
    } else if (arg == "--no-crash-symbolizer") {
      opts.vm_cfg.enable_crash_symbolizer = false;
    } else if (arg == "--perf-map") {
      opts.vm_cfg.enable_perf_map = true;
    } else if (arg == "--gdb-jit") {
      opts.vm_cfg.enable_gdb_jit = true;
    } else if (arg == "--no-hugepages") {
      opts.vm_cfg.enable_hugepages = false;
      setenv("LLVMVM_HUGEPAGES", "0", 1);  // For re-executed child processes
    } else if (arg == "--cache-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.object_cache_dir = std::string(v);
    } else if (arg.starts_with("--cache-dir=")) {
      opts.vm_cfg.object_cache_dir = std::string(arg.substr(12));
    } else if (arg == "--no-cache") {
      opts.vm_cfg.enable_object_cache = false;
    } else if (arg == "-j" || arg == "--threads") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.compile_threads =
          static_cast<uint32_t>(std::strtoul(std::string(v).c_str(), nullptr, 10));
    } else if (arg.starts_with("--threads=")) {
      opts.vm_cfg.compile_threads =
          static_cast<uint32_t>(std::strtoul(std::string(arg.substr(10)).c_str(), nullptr, 10));
    } else if (arg.starts_with("--opt=")) {
      opts.vm_cfg.codegen_opt_level =
          static_cast<uint8_t>(std::strtoul(std::string(arg.substr(6)).c_str(), nullptr, 10));
    } else if (arg == "--entry") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      opts.vm_cfg.entry_symbol = std::string(v);
    } else if (arg.starts_with("--entry=")) {
      opts.vm_cfg.entry_symbol = std::string(arg.substr(8));
    } else if (arg == "-v" || arg == "--verbose") {
      opts.vm_cfg.verbose = true;
    } else {
      std::cerr << "[llvmvm:zygote] unknown option: " << arg << "\n";
      return 2;
    }
  }

  if (opts.vm_cfg.manifest_path.empty() || opts.socket_path.empty()) {
    std::cerr << "[llvmvm:zygote] error: --manifest and --socket are required\n";
    return 2;
  }

  if (!opts.save_warmset_path.empty() && !opts.learn_descendants && !opts.auto_grow_warmset) {
    std::cerr << "[llvmvm:zygote] error: --save-warmset requires --learn-descendants "
                 "or --auto-grow-warmset\n";
    return 2;
  }

  const int rc = llvmvm::runTestZygoteServer(opts);
  std::cout.flush();
  std::cerr.flush();
  std::fflush(nullptr);
  _exit(rc);
}

int runPrewarmCacheSubcommand(int argc, char** argv, llvmvm::VMConfig cfg) {
  constexpr const char* kTag = "[llvmvm:prewarm] ";
  llvmvm::jit::PrewarmCacheOptions opts;
  opts.threads = cfg.compile_threads;
  std::vector<std::string> warmsets;
  bool use_warmsets = false;

  for (int i = 2; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    // Accepts "--flag value" and "--flag=value".
    bool missing_value = false;
    auto takeValue = [&](std::string_view flag, std::string& out) {
      if (arg == flag) {
        if (i + 1 >= argc) {
          missing_value = true;
        } else {
          out = argv[++i];
        }
        return true;
      }
      if (arg.size() > flag.size() && arg.starts_with(flag) && arg[flag.size()] == '=') {
        out = arg.substr(flag.size() + 1);
        return true;
      }
      return false;
    };
    auto parseNumber = [&](const std::string& text, auto& out) {
      char* end = nullptr;
      const unsigned long long n = std::strtoull(text.c_str(), &end, 10);
      if (text.empty() || text[0] == '-' || *end) {
        std::cerr << kTag << "invalid number for " << arg << ": '" << text << "'\n";
        return false;
      }
      out = static_cast<std::remove_reference_t<decltype(out)>>(n);
      return true;
    };

    std::string value;
    if (arg == "-h" || arg == "--help") {
      printUsage(argv[0]);
      return 0;
    } else if (takeValue("--opt", value)) {
      if (!missing_value && value != "1" && value != "2") {
        std::cerr << kTag << "--opt must be 1 or 2\n";
        return 2;
      }
      opts.opt_level = value == "1" ? 1 : 2;
    } else if (takeValue("--manifest", value)) {
      cfg.manifest_path = value;
    } else if (takeValue("--warmset", value)) {
      use_warmsets = true;
      warmsets.push_back(value);
    } else if (takeValue("--warmset-dir", value)) {
      use_warmsets = true;
      const auto files = llvmvm::listWarmsetFilesInDir(value);
      warmsets.insert(warmsets.end(), files.begin(), files.end());
    } else if (takeValue("--overlay-dir", value)) {
      cfg.obj_overlay_dir = value;
    } else if (takeValue("--cache-dir", value)) {
      cfg.object_cache_dir = value;
    } else if (takeValue("-j", value) || takeValue("--threads", value)) {
      if (!missing_value && !parseNumber(value, opts.threads)) return 2;
    } else if (takeValue("--limit", value)) {
      if (!missing_value && !parseNumber(value, opts.limit)) return 2;
    } else if (arg == "-v" || arg == "--verbose") {
      cfg.verbose = true;
    } else if (!arg.starts_with("-") && cfg.manifest_path.empty()) {
      cfg.manifest_path = arg;
    } else {
      std::cerr << kTag << "unexpected argument: " << arg << "\n";
      return 2;
    }
    if (missing_value) {
      std::cerr << kTag << "missing value for " << arg << "\n";
      return 2;
    }
  }
  if (cfg.manifest_path.empty()) {
    std::cerr << kTag << "no manifest given\n";
    return 2;
  }

  llvmvm::jit::WarmsetData ws;
  if (use_warmsets) {
    // Falling back to the whole manifest could compile many times more than intended.
    if (warmsets.empty()) {
      std::cerr << kTag << "no *.warmset files found\n";
      return 2;
    }
    if (auto err = llvmvm::mergeWarmsetFiles(warmsets, ws); err) {
      std::cerr << kTag << err.message << "\n";
      return 1;
    }
  }
  auto res = llvmvm::jit::JITEngine::prewarmObjectCache(cfg, use_warmsets ? &ws : nullptr, opts);
  if (!res.ok()) {
    std::cerr << kTag << res.error().message << "\n";
    return 1;
  }
  const auto& st = res.value();
  std::cout << "prewarm-cache: selected=" << st.selected << " cached=" << st.cached
            << " compiled=" << st.compiled << " failed=" << st.failed
            << " remaining=" << st.remaining << " unknown=" << st.unknown
            << " elapsed_ms=" << static_cast<long long>(st.elapsed_ms) << "\n";
  return st.failed ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  const std::string self_exe = getSelfExePath();
  const std::string auto_manifest = self_exe.empty() ? "" : (self_exe + ".llvmvm.manifest");

  const bool first_is_cli_cmd =
      argc >= 2 && (std::string_view(argv[1]) == "run" ||
                    std::string_view(argv[1]) == "zygote" ||
                    std::string_view(argv[1]) == "prewarm-cache" ||
                    std::string_view(argv[1]) == "version" ||
                    std::string_view(argv[1]) == "--help" ||
                    std::string_view(argv[1]) == "-h");

  llvmvm::VMConfig cfg;
  applyEnvOverrides(cfg);

  // Auto-discovering launcher mode (e.g. out/LlvmVm/chrome-vm + chrome-vm.llvmvm.manifest).
  if (!auto_manifest.empty() && !first_is_cli_cmd &&
      std::filesystem::exists(auto_manifest)) {
    bool has_single_process_tests = false;
    bool has_gtest_list_tests = false;
    bool has_gtest_filter = false;
    bool has_test_launcher_jobs = false;
    bool has_type_flag = false;
    bool has_no_sandbox = false;
    std::string_view type_val;
    for (int i = 1; i < argc; ++i) {
      std::string_view a(argv[i]);
      if (a == "--single-process-tests") has_single_process_tests = true;
      else if (a == "--gtest_list_tests") has_gtest_list_tests = true;
      else if (a == "--gtest_filter" || a.starts_with("--gtest_filter=")) has_gtest_filter = true;
      else if (a == "--test-launcher-jobs" || a.starts_with("--test-launcher-jobs="))
        has_test_launcher_jobs = true;
      else if (a.starts_with("--type=")) {
        has_type_flag = true;
        type_val = a.substr(7);
      } else if (a == "--type" && i + 1 < argc) {
        has_type_flag = true;
        type_val = argv[++i];
      } else if (a == "--no-sandbox" || a == "--no-zygote-sandbox") {
        has_no_sandbox = true;
      }
    }

    const char* tz_env = std::getenv("LLVMVM_TEST_ZYGOTE");
    const bool tz_disabled = (tz_env && std::string_view(tz_env) == "0");
    const bool tz_forced = (tz_env && std::string_view(tz_env) == "1");
    const char* tz_sock_env = std::getenv("LLVMVM_TEST_ZYGOTE_SOCK");
    const std::string tz_sock = (tz_sock_env && *tz_sock_env) ? std::string(tz_sock_env) : "";
    const char* sp_env = std::getenv("LLVMVM_SUBPROC_ZYGOTE");
    const bool sp_disabled = (sp_env && std::string_view(sp_env) == "0");
    const bool sp_enabled = (sp_env && std::string_view(sp_env) == "1");
    const char* sp_sock_env = std::getenv("LLVMVM_SUBPROC_ZYGOTE_SOCK");
    const std::string sp_sock = (sp_sock_env && *sp_sock_env) ? std::string(sp_sock_env) : "";
    const char* ws_env = std::getenv("LLVMVM_WARMSET_PATH");
    const std::string warmset_path =
        (ws_env && *ws_env) ? std::string(ws_env) : (auto_manifest + ".warmset");
    const char* ws_dir_env = std::getenv("LLVMVM_WARMSET_DIR");
    const std::string warmset_dir =
        (ws_dir_env && *ws_dir_env) ? std::string(ws_dir_env) : "";

    auto tryDelegateToZygote = [&](const std::string& sock_path) {
      auto cres = llvmvm::runTestZygoteClient(sock_path, argc, argv);
      if (cres.delegated) {
        if (cres.signaled && cres.signal_num > 0) {
          struct rlimit rl {0, 0};
          (void)setrlimit(RLIMIT_CORE, &rl);
          std::signal(cres.signal_num, SIG_DFL);
          (void)raise(cres.signal_num);
          _exit(128 + cres.signal_num);
        }
        _exit(cres.exit_code);
      }
    };

    // 1a. Thin client fast path (before VM initialization!): delegate top-level test
    //     launchers, --gtest_list_tests, and --single-process-tests workers whenever
    //     LLVMVM_TEST_ZYGOTE_SOCK is set (FR-011).
    if (!tz_disabled && !tz_sock.empty() && !has_type_flag) {
      tryDelegateToZygote(tz_sock);
      // On stale warmset or unreachable zygote, fall through to normal local execution.
    }

    // 1b. Thin client fast path for eligible multi-process child roles (--type=<role>).
    if (!tz_disabled && !sp_disabled && !sp_sock.empty() && has_type_flag &&
        !has_gtest_list_tests &&
        llvmvm::isEligibleSubprocType(type_val, has_no_sandbox)) {
      tryDelegateToZygote(sp_sock);
      // On stale warmset or unreachable zygote, fall through to normal local execution.
    }

    cfg.manifest_path = auto_manifest;
    cfg.virtual_exe_path = self_exe;
    cfg.guest_argv.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
      cfg.guest_argv.emplace_back(argv[i]);
    }
    cfg.role = llvmvm::detectProcessRole(cfg.guest_argv, /*is_chrome_launcher=*/true);

    // 2. Parent auto-zygote spawner: launch `self_exe zygote` in parallel with parent init
    //    whenever a recorded warmset exists for multi-process gtest runs.
    pid_t spawned_zygote_pid = -1;
    std::string spawned_zygote_sock;
    bool set_subproc_sock_env = false;
    std::error_code ws_ec;
    const bool has_warmset_source =
        std::filesystem::exists(warmset_path, ws_ec) ||
        (!warmset_dir.empty() && std::filesystem::is_directory(warmset_dir, ws_ec));
    const bool should_spawn_zygote =
        !tz_disabled && tz_sock.empty() && !has_single_process_tests &&
        !has_gtest_list_tests && !has_type_flag &&
        (has_gtest_filter || has_test_launcher_jobs || tz_forced) &&
        has_warmset_source;

    if (should_spawn_zygote) {
      if (cfg.enable_object_cache) {
        std::string cache_dir = cfg.object_cache_dir.empty() ? llvmvm::defaultObjectCacheDir()
                                                             : cfg.object_cache_dir;
        if (!cache_dir.empty()) {
          setenv("LLVMVM_CACHE_DIR", cache_dir.c_str(), 0);
        }
      }
      const pid_t parent_pid = getpid();
      spawned_zygote_sock =
          "/tmp/llvmvm-tz-" + std::to_string(static_cast<long>(parent_pid)) + ".sock";
      unlink(spawned_zygote_sock.c_str());

      pid_t zpid = fork();
      if (zpid == 0) {
        // Keep auto-spawned zygote off parent's stdin/stdout pipes so test output stays clean.
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
          (void)dup2(devnull, STDIN_FILENO);
          (void)dup2(devnull, STDOUT_FILENO);
          if (devnull > STDERR_FILENO) close(devnull);
        }
        std::string ppid_str = std::to_string(static_cast<long>(parent_pid));
        std::vector<std::string> zargs = {
            self_exe,
            "zygote",
            "--manifest",
            auto_manifest,
            "--socket",
            spawned_zygote_sock,
            "--warmset",
            warmset_path,
            "--virtual-exe",
            self_exe,
            "--parent-pid",
            ppid_str,
            "--exit-on-stale",
        };
        if (!warmset_dir.empty()) {
          zargs.push_back("--warmset-dir");
          zargs.push_back(warmset_dir);
        }
        if (!cfg.obj_overlay_dir.empty()) {
          zargs.push_back("--overlay-dir");
          zargs.push_back(cfg.obj_overlay_dir);
        }
        if (sp_enabled) {
          zargs.push_back("--share-subproc-zygote");
          for (const char* role_suf : {"gpu", "renderer", "utility", "zygote"}) {
            std::string role_ws = warmset_path + "." + role_suf;
            std::error_code rec;
            if (std::filesystem::exists(role_ws, rec)) {
              zargs.push_back("--extra-warmset");
              zargs.push_back(std::move(role_ws));
            }
          }
        }
        if (cfg.verbose) zargs.push_back("--verbose");
        std::vector<char*> zargv;
        zargv.reserve(zargs.size() + 1);
        for (auto& a : zargs) zargv.push_back(a.data());
        zargv.push_back(nullptr);
        execv(self_exe.c_str(), zargv.data());
        _exit(127);
      } else if (zpid > 0) {
        spawned_zygote_pid = zpid;
        setenv("LLVMVM_TEST_ZYGOTE_SOCK", spawned_zygote_sock.c_str(), 1);
        if (sp_enabled && sp_sock.empty()) {
          setenv("LLVMVM_SUBPROC_ZYGOTE_SOCK", spawned_zygote_sock.c_str(), 0);
          set_subproc_sock_env = true;
        }
      } else {
        spawned_zygote_sock.clear();
      }
    }

    const llvmvm::ProcessRole launcher_role = cfg.role;
    const bool verbose_flag = cfg.verbose;
    const auto direct_ws_paths = cfg.preload_warmset_paths;
    const auto direct_ws_dirs = cfg.preload_warmset_dirs;
    const bool is_subproc_role = (launcher_role == llvmvm::ProcessRole::Zygote ||
                                  launcher_role == llvmvm::ProcessRole::Renderer ||
                                  launcher_role == llvmvm::ProcessRole::Gpu ||
                                  launcher_role == llvmvm::ProcessRole::Utility);
    llvmvm::LLVMVM vm(std::move(cfg));

    if (spawned_zygote_pid > 0) {
      // Overlap parent VM initialization with zygote warmset preloading.
      if (auto init_err = vm.initialize(); init_err) {
        terminateAndReapZygote(spawned_zygote_pid, spawned_zygote_sock);
        std::cerr << "[llvmvm] fatal: " << init_err.message << "\n";
        return 127;
      }
      if (!llvmvm::waitForTestZygoteReady(spawned_zygote_pid, spawned_zygote_sock, 120000)) {
        if (verbose_flag) {
          std::cerr << "[llvmvm] warning: test zygote failed to become ready; "
                       "proceeding without zygote\n";
        }
        unsetenv("LLVMVM_TEST_ZYGOTE_SOCK");
        if (set_subproc_sock_env) unsetenv("LLVMVM_SUBPROC_ZYGOTE_SOCK");
        terminateAndReapZygote(spawned_zygote_pid, spawned_zygote_sock);
      }
    } else if (!is_subproc_role && (!direct_ws_paths.empty() || !direct_ws_dirs.empty())) {
      // FR-012: Parallel pre-main() warmset preloading for direct browser/standalone launches.
      preloadDirectWarmsetsIfConfigured(vm, direct_ws_paths, direct_ws_dirs, verbose_flag);
    }

    auto res = vm.runMain(argc, argv);
    terminateAndReapZygote(spawned_zygote_pid, spawned_zygote_sock);
    if (!res.ok()) {
      std::cerr << "[llvmvm] fatal: " << res.error().message << "\n";
      return 127;
    }
    const int rc = res.value();

    // 3. Auto-record `.warmset` on clean exit for future multi-process runs.
    if (rc == 0) {
      if (const char* rec_dir_env = std::getenv("LLVMVM_RECORD_WARMSET_DIR");
          rec_dir_env && *rec_dir_env) {
        if (auto werr = vm.recordWarmsetToDir(rec_dir_env, launcher_role);
            werr && verbose_flag) {
          std::cerr << "[llvmvm] warning: recordWarmsetToDir failed: " << werr.message << "\n";
        }
      }
      const char* rec_env = std::getenv("LLVMVM_RECORD_WARMSET");
      const char* rec_role_env = std::getenv("LLVMVM_RECORD_WARMSET_ROLE");
      const bool rec_role = (rec_role_env && std::string_view(rec_role_env) == "1");
      if (rec_env && *rec_env) {
        if (!is_subproc_role) {
          if (auto werr = vm.saveWarmsetFile(rec_env, /*min_bitcode_modules=*/1);
              werr && verbose_flag) {
            std::cerr << "[llvmvm] warning: saveWarmsetFile failed: " << werr.message << "\n";
          }
        } else if (rec_role) {
          std::string role_path =
              std::string(rec_env) + "." + std::string(llvmvm::processRoleToString(launcher_role));
          if (auto werr = vm.saveWarmsetFile(role_path, /*min_bitcode_modules=*/1);
              werr && verbose_flag) {
            std::cerr << "[llvmvm] warning: saveWarmsetFile failed: " << werr.message << "\n";
          }
        }
      } else if (!is_subproc_role && has_single_process_tests && !tz_disabled && tz_sock.empty() &&
                 !std::filesystem::exists(warmset_path, ws_ec)) {
        if (auto werr = vm.saveWarmsetFile(warmset_path, /*min_bitcode_modules=*/1000);
            werr && verbose_flag) {
          std::cerr << "[llvmvm] warning: auto-record warmset failed: " << werr.message << "\n";
        }
      }
    }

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
  if (std::string_view(argv[1]) == "zygote") {
    return runZygoteSubcommand(argc, argv, std::move(cfg));
  }
  if (std::string_view(argv[1]) == "prewarm-cache") {
    return runPrewarmCacheSubcommand(argc, argv, std::move(cfg));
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
    } else if (arg.starts_with("--overlay-dir=")) {
      cfg.obj_overlay_dir = std::string(arg.substr(14));
    } else if (arg == "--overlay-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.obj_overlay_dir = std::string(v);
    } else if (arg.starts_with("--warmset=")) {
      cfg.preload_warmset_paths.emplace_back(arg.substr(10));
    } else if (arg == "--warmset") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.preload_warmset_paths.emplace_back(v);
    } else if (arg.starts_with("--warmset-dir=")) {
      cfg.preload_warmset_dirs.emplace_back(arg.substr(14));
    } else if (arg == "--warmset-dir") {
      std::string_view v;
      if (!requireVal(arg, v)) return 2;
      cfg.preload_warmset_dirs.emplace_back(v);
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
    } else if (arg == "--no-crash-symbolizer") {
      cfg.enable_crash_symbolizer = false;
    } else if (arg == "--perf-map") {
      cfg.enable_perf_map = true;
    } else if (arg == "--gdb-jit") {
      cfg.enable_gdb_jit = true;
    } else if (arg == "--no-hugepages") {
      cfg.enable_hugepages = false;
      setenv("LLVMVM_HUGEPAGES", "0", 1);  // For re-executed child processes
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

  const bool verbose_flag = cfg.verbose;
  const auto direct_ws_paths = cfg.preload_warmset_paths;
  const auto direct_ws_dirs = cfg.preload_warmset_dirs;
  const bool allow_direct_ws =
      (cfg.role == llvmvm::ProcessRole::Standalone || cfg.role == llvmvm::ProcessRole::Browser);
  llvmvm::LLVMVM vm(std::move(cfg));
  if (allow_direct_ws && (!direct_ws_paths.empty() || !direct_ws_dirs.empty())) {
    preloadDirectWarmsetsIfConfigured(vm, direct_ws_paths, direct_ws_dirs, verbose_flag);
  }
  auto res = vm.runMain(argc, argv);
  if (!res.ok()) {
    std::cerr << "[llvmvm] error: " << res.error().message << "\n";
    return 127;
  }
  if (res.value() == 0) {
    if (const char* rec_dir_env = std::getenv("LLVMVM_RECORD_WARMSET_DIR");
        rec_dir_env && *rec_dir_env) {
      if (auto werr = vm.recordWarmsetToDir(rec_dir_env, vm.config().role);
          werr && verbose_flag) {
        std::cerr << "[llvmvm] warning: recordWarmsetToDir failed: " << werr.message << "\n";
      }
    }
    if (const char* rec_env = std::getenv("LLVMVM_RECORD_WARMSET"); rec_env && *rec_env) {
      if (auto werr = vm.saveWarmsetFile(rec_env, /*min_bitcode_modules=*/1);
          werr && verbose_flag) {
        std::cerr << "[llvmvm] warning: saveWarmsetFile failed: " << werr.message << "\n";
      }
    }
  }
  return res.value();
}
