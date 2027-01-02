// Unified VM lifecycle & ISwapBackend implementation.
#include "llvmvm/vm/vm.h"

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/MemoryBuffer.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "llvmvm/core/logging.h"
#include "llvmvm/core/util.h"
#include "llvmvm/index/indexer.h"
#include "llvmvm/ir/loader.h"
#include "llvmvm/ir/passes.h"
#include "llvmvm/jit/crash_handler.h"
#include "llvmvm/jit/demand_compiler.h"
#include "llvmvm/jit/symbol_registry.h"
#include "llvmvm/vm/zygote_fd_util.h"

extern char** environ;

namespace llvmvm {

namespace {

LLVMVM* g_active_vm = nullptr;

std::string generateSessionId() {
  auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
  return "sess-" + std::to_string(static_cast<long>(getpid())) + "-" +
         std::to_string(now_ms);
}

std::string parentDirOf(const std::string& path) {
  if (path.empty()) return {};
  std::error_code ec;
  auto p = std::filesystem::path(path).parent_path();
  return p.empty() ? std::string(".") : p.string();
}

std::string toLowerStripUnderscores(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c == '_') continue;
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

std::string stripUnderscores(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (c == '_') continue;
    out.push_back(static_cast<char>(c));
  }
  return out;
}

// Strips trailing gtest suite suffixes (e.g. "PrefetchServiceTest" -> "prefetchservice")
// so anonymous-namespace TEST_P suites still match "*_unittest.o" / "*_browsertest.o"
// filenames (where "unittest" inserts "uni" before "test").
std::string deriveSuiteStem(std::string_view lower_no_underscore) {
  static constexpr std::string_view kSuiteSuffixes[] = {
      "interactiveuitest", "interactiveuitests",
      "browsertest", "browsertests",
      "unittest", "unittests",
      "pixeltest", "pixeltests",
      "perftest", "perftests",
      "apitest", "apitests",
      "datatest", "datatests",
      "tests", "test",
  };
  for (std::string_view suf : kSuiteSuffixes) {
    if (lower_no_underscore.size() > suf.size() &&
        lower_no_underscore.ends_with(suf)) {
      std::string_view stem =
          lower_no_underscore.substr(0, lower_no_underscore.size() - suf.size());
      if (stem.size() >= 4) return std::string(stem);
    }
  }
  return {};
}

// Extracts the normalized basename stem of a test-registration object file
// (e.g. "obj/.../template_url_service_util_unittest.o" -> "templateurlserviceutil")
// so anonymous-namespace fixtures with an extra suffix word (e.g. "...LoadTest")
// still match their owning translation unit.
std::string deriveTestFileStem(std::string_view file_path) {
  std::string_view base = util::baseName(file_path);
  const size_t dot = base.rfind('.');
  if (dot != std::string_view::npos) base = base.substr(0, dot);
  std::string norm = toLowerStripUnderscores(base);
  std::string stem = deriveSuiteStem(norm);
  // Require >= 8 chars to avoid broad single-word stems (e.g. "sample", "util").
  return stem.size() >= 8 ? stem : std::string{};
}

bool isTestRegistrationFile(std::string_view file_path) {
  return util::isTestRegistrationPath(file_path);
}

Error writeWarmsetDataAtomic(const std::string& path,
                             const jit::WarmsetData& ws,
                             bool verbose);

std::string longestNonWildcardSegment(std::string_view part) {
  std::string best;
  size_t i = 0;
  while (i < part.size()) {
    while (i < part.size() && (part[i] == '/' || part[i] == '*' || part[i] == '?')) {
      ++i;
    }
    size_t start = i;
    while (i < part.size() && part[i] != '/' && part[i] != '*' && part[i] != '?') {
      ++i;
    }
    std::string_view seg = part.substr(start, i - start);
    if (seg.size() >= 3 && seg.size() > best.size()) {
      best.assign(seg);
    }
  }
  return best;
}

std::optional<std::vector<std::string>> parsePositiveGtestNeedles(
    std::string_view filter_expr) {
  const size_t minus_pos = filter_expr.find('-');
  std::string_view positive = (minus_pos == std::string_view::npos)
                                  ? filter_expr
                                  : filter_expr.substr(0, minus_pos);
  if (positive.empty()) return std::nullopt;

  std::vector<std::string> needles;
  size_t pos = 0;
  while (pos <= positive.size()) {
    size_t colon = positive.find(':', pos);
    std::string_view pat = (colon == std::string_view::npos)
                               ? positive.substr(pos)
                               : positive.substr(pos, colon - pos);
    if (!pat.empty()) {
      const size_t dot = pat.find('.');
      std::string needle;
      if (dot != std::string_view::npos) {
        needle = longestNonWildcardSegment(pat.substr(0, dot));
        if (needle.empty()) {
          needle = longestNonWildcardSegment(pat.substr(dot + 1));
        }
      } else {
        needle = longestNonWildcardSegment(pat);
      }
      if (needle.empty()) {
        // Contains a catch-all or too-short pattern (e.g. "*" or "*.*").
        return std::nullopt;
      }
      if (std::find(needles.begin(), needles.end(), needle) == needles.end()) {
        needles.push_back(std::move(needle));
      }
    }
    if (colon == std::string_view::npos) break;
    pos = colon + 1;
  }
  if (needles.empty()) return std::nullopt;
  return needles;
}

std::optional<std::unordered_set<ModuleId>> computeAllowedCtorModules(
    const index::ManifestReader& manifest,
    const VMConfig& cfg,
    int argc,
    char** argv) {
  if (const char* env = std::getenv("LLVMVM_NO_GTEST_CTOR_PRUNE");
      env && std::string_view(env) == "1") {
    return std::nullopt;
  }

  const auto ctors = manifest.getConstructors();
  if (ctors.empty()) return std::nullopt;

  // Partition constructors into always-kept runtime ctors vs prunable test-registration ctors.
  std::unordered_set<ModuleId> allowed;
  std::unordered_set<ModuleId> seen_test_mods;
  std::vector<std::pair<ModuleId, std::string>> test_candidates;
  for (const auto& c : ctors) {
    if (c.priority < 65535) {
      allowed.insert(c.module_id);
      continue;
    }
    auto desc = manifest.getModule(c.module_id);
    if (!desc.has_value() || !isTestRegistrationFile(desc->file_path)) {
      allowed.insert(c.module_id);
      continue;
    }
    if (seen_test_mods.insert(c.module_id).second) {
      test_candidates.emplace_back(c.module_id, desc->file_path);
    }
  }
  std::erase_if(test_candidates, [&](const auto& p) {
    return allowed.contains(p.first);
  });
  if (test_candidates.empty()) return std::nullopt;

  // Collect guest argv view for role and --gtest_filter detection.
  std::vector<std::string> argv_view;
  if (!cfg.guest_argv.empty()) {
    argv_view = cfg.guest_argv;
  } else {
    for (int i = 0; i < argc; ++i) {
      argv_view.emplace_back(argv[i]);
    }
  }

  ProcessRole role = cfg.role;
  const ProcessRole detected = detectProcessRole(argv_view, /*is_chrome_launcher=*/false);
  if (detected != ProcessRole::Standalone) {
    role = detected;
  }

  // Case A: Chromium child subprocesses never run gtest suites.
  if (role == ProcessRole::Zygote || role == ProcessRole::Renderer ||
      role == ProcessRole::Gpu || role == ProcessRole::Utility) {
    LLVMVM_LOG_INFO("vm", "ctor prune (" << processRoleToString(role) << "): kept "
                                         << allowed.size() << ", pruned "
                                         << test_candidates.size()
                                         << " test-registration ctor modules");
    return allowed;
  }

  // Case B: Selective --gtest_filter pruning in test runner processes.
  std::optional<std::string> filter_expr;
  bool listing = false;
  auto readGtestFlagfile = [&](std::string_view path) {
    if (path.empty()) return;
    std::ifstream in(std::string(path), std::ios::binary);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      std::string_view sv = util::trim(line);
      if (sv.empty()) continue;
      if (sv == "--gtest_list_tests") {
        listing = true;
      } else if (sv.starts_with("--gtest_filter=")) {
        filter_expr = std::string(sv.substr(15));
      }
    }
  };
  for (size_t i = 0; i < argv_view.size(); ++i) {
    std::string_view a = argv_view[i];
    if (a == "--gtest_list_tests") {
      listing = true;
    } else if (a.starts_with("--gtest_filter=")) {
      filter_expr = std::string(a.substr(15));
    } else if (a == "--gtest_filter" && i + 1 < argv_view.size()) {
      filter_expr = argv_view[++i];
    } else if (a.starts_with("--gtest_flagfile=")) {
      readGtestFlagfile(a.substr(17));
    } else if (a == "--gtest_flagfile" && i + 1 < argv_view.size()) {
      readGtestFlagfile(argv_view[++i]);
    }
  }
  // Some launchers drop the filter from their discovery subprocess. Never let an
  // inherited hint narrow an explicit filter (including a wildcard) or a normal run.
  if (listing && !filter_expr) {
    if (const char* hint = std::getenv("LLVMVM_GTEST_FILTER_HINT")) {
      filter_expr = std::string(hint);
    }
  }
  if (!filter_expr.has_value()) return std::nullopt;

  auto needles_opt = parsePositiveGtestNeedles(*filter_expr);
  if (!needles_opt.has_value()) return std::nullopt;
  const auto& needles = *needles_opt;

  std::vector<std::string> needles_norm;
  std::vector<std::pair<std::string, std::string>> needles_boundary;
  needles_norm.reserve(needles.size() * 2);
  needles_boundary.reserve(needles.size());
  for (const auto& n : needles) {
    std::string orig_no_us = stripUnderscores(n);
    std::string norm = toLowerStripUnderscores(n);
    std::string stem = deriveSuiteStem(norm);
    if (!norm.empty()) {
      needles_boundary.emplace_back(norm, std::move(orig_no_us));
      needles_norm.push_back(std::move(norm));
    }
    if (!stem.empty()) needles_norm.push_back(std::move(stem));
  }

  std::unordered_set<ModuleId> unmatched_candidates;
  size_t kept_tests = 0;
  for (const auto& [mid, path] : test_candidates) {
    const std::string path_norm = toLowerStripUnderscores(path);
    bool matched = false;
    for (const auto& n : needles_norm) {
      if (!n.empty() && path_norm.find(n) != std::string::npos) {
        matched = true;
        break;
      }
    }
    if (!matched) {
      const std::string file_stem = deriveTestFileStem(path);
      if (!file_stem.empty()) {
        for (const auto& [lower_n, orig_no_us] : needles_boundary) {
          if (!lower_n.starts_with(file_stem)) continue;
          if (orig_no_us.size() == file_stem.size() ||
              std::isupper(static_cast<unsigned char>(orig_no_us[file_stem.size()])) ||
              std::isdigit(static_cast<unsigned char>(orig_no_us[file_stem.size()]))) {
            matched = true;
            break;
          }
        }
      }
    }
    if (matched) {
      allowed.insert(mid);
      ++kept_tests;
    } else {
      unmatched_candidates.insert(mid);
    }
  }

  if (!unmatched_candidates.empty()) {
    auto sym_matches =
        manifest.collectModulesMatchingPatterns(unmatched_candidates, needles);
    for (ModuleId mid : sym_matches) {
      allowed.insert(mid);
      ++kept_tests;
    }
  }

  const size_t pruned = test_candidates.size() - kept_tests;
  LLVMVM_LOG_INFO("vm", "ctor prune (--gtest_filter): kept "
                            << allowed.size() << " (" << kept_tests
                            << " matching test), pruned " << pruned
                            << " unrelated test-registration ctor modules");
  return allowed;
}

}  // namespace

LLVMVM::LLVMVM(VMConfig cfg) : cfg_(std::move(cfg)) {}

LLVMVM::~LLVMVM() { shutdown(); }

Error LLVMVM::initialize() {
  if (initialized_) return Error::success();

  // 1. Propagate session ID via environment so all Chromium subprocesses join the same session.
  if (cfg_.session_id.empty()) {
    if (const char* env_sess = std::getenv("LLVMVM_SESSION"); env_sess && *env_sess) {
      cfg_.session_id = env_sess;
    } else {
      cfg_.session_id = generateSessionId();
    }
  }
  setenv("LLVMVM_SESSION", cfg_.session_id.c_str(), 1);

  if (cfg_.control_dir.empty()) {
    cfg_.control_dir = defaultControlBaseDir();
  }
  if (cfg_.object_cache_dir.empty()) {
    cfg_.object_cache_dir = defaultObjectCacheDir();
  }
  // Propagate resolved cache dir so subprocesses keep sharing the warm ObjectCache
  // even when test harnesses (e.g. Chromium browser_tests) rewrite XDG_CACHE_HOME.
  if (cfg_.enable_object_cache && !cfg_.object_cache_dir.empty()) {
    setenv("LLVMVM_CACHE_DIR", cfg_.object_cache_dir.c_str(), 0);
  }
  if (!cfg_.obj_overlay_dir.empty()) {
    setenv("LLVMVM_OBJ_OVERLAY_DIR", cfg_.obj_overlay_dir.c_str(), 0);
  }

  // Options that came from the command line must reach re-executed child processes too.
  if (!cfg_.enable_crash_symbolizer) setenv("LLVMVM_NO_CRASH_SYMBOLIZER", "1", 1);
  if (cfg_.enable_perf_map) setenv("LLVMVM_PERF_MAP", "1", 1);
  if (cfg_.enable_gdb_jit) setenv("LLVMVM_GDB_JIT", "1", 1);

  // Compile optional --interpret regex early so invalid regex fails fast.
  if (!cfg_.interpret_filter_regex.empty()) {
    try {
      interpret_filter_re_.emplace(cfg_.interpret_filter_regex);
    } catch (const std::regex_error& e) {
      return Error::make(ErrorCode::InvalidArgument,
                         std::string("invalid --interpret regex: ") + e.what());
    }
  }

  // Chromium's Linux Zygote (`content/zygote/zygote_main_linux.cc:146`) enforces
  // `CHECK(sandbox::ThreadHelpers::IsSingleThreaded())` before forking renderers.
  // Keep Zygote strictly single-threaded: force compile_threads = 1 and defer
  // ControlServer::start() until afterForkChild() in forked renderer/utility children!
  if (cfg_.role == ProcessRole::Zygote) {
    cfg_.compile_threads = 1;
  }

  // 2. Open pre-built manifest OR auto-index direct input files into a temporary manifest.
  if (auto err = prepareManifest(); err) return err;

  // 3. Reserve 2 GiB contiguous VMArena & initialize TrampolineTable, MetadataStore, EpochReclaimer.
  arena_ = std::make_unique<VMArena>();
  if (auto err = arena_->initialize(cfg_.arena_total_bytes,
                                    cfg_.trampoline_arena_bytes,
                                    cfg_.dispatch_table_bytes);
      err) {
    return err;
  }

  trampolines_ = std::make_unique<hotswap::TrampolineTable>();
  if (auto err = trampolines_->initialize(arena_.get()); err) return err;

  metadata_ = std::make_unique<hotswap::MetadataStore>();
  reclaimer_ = std::make_unique<hotswap::EpochReclaimer>(
      cfg_.reclaim_mode, cfg_.retired_memory_budget_bytes);
  reclaimer_->setReclaimCallback(
      [this](hotswap::GenerationResourceHandle h) { reclaimGeneration(h); });

  cache_ = std::make_unique<jit::ObjectCache>(cfg_.object_cache_dir, cfg_.enable_object_cache);
  init_runner_ = std::make_unique<jit::InitRunner>();

  // 4. Initialize RuntimeShims & Guest External Library Pool (strict guest-first isolation).
  shims_ = std::make_unique<jit::RuntimeShims>();
  if (auto err = shims_->initialize(
          cfg_,
          [this](std::string_view sym) -> void* {
            return resolveGuestOrExternalSymbol(sym);
          });
      err) {
    return err;
  }
  if (auto err = loadExternalLibraries(); err) return err;

  // 5. Initialize Tier 0 IRInterpreter & Tier 1 JITEngine with bidirectional wiring.
  interp_ = std::make_unique<interp::IRInterpreter>(
      cfg_, trampolines_.get(), metadata_.get(), reclaimer_.get());
  if (!cfg_.trace_ir_regex.empty()) {
    interp_->setTraceRegex(cfg_.trace_ir_regex);
  }
  interp_->setSymbolResolver([this](std::string_view name) -> void* {
    return resolveGuestOrExternalSymbol(name);
  });
  if (cfg_.tier_policy == TierPolicy::Auto) {
    interp_->setTierUpCallback(
        [this](std::string_view canonical_name, const std::string& module_id) {
          handleTierUpRequest(canonical_name, module_id);
        });
  }

  jit_ = std::make_unique<jit::JITEngine>(
      cfg_, arena_.get(), manifest_.get(), trampolines_.get(),
      metadata_.get(), cache_.get(), shims_.get());

  demand_compiler_ = std::make_unique<jit::DemandCompiler>(
      manifest_.get(), std::string(manifest_->baseDir()), cfg_.obj_overlay_dir);
  jit_->setDemandCompiler(demand_compiler_.get());

  // Enable lazy `.meta` hydration so warm Chrome startup skips eager MetadataStore
  // deserialization/registration (hydrating only requested modules on swap/inspect).
  jit_->setLazyMetadataHydration(true);
  jit_->setDeferredMetadataCountCallback(
      [this](size_t extra_modules, size_t extra_symbols) {
        if (metadata_) {
          metadata_->setDeferredCounts(extra_modules, extra_symbols);
        }
      });
  metadata_->setHydrator([this](std::string_view module_or_source) {
    if (!jit_) return;
    if (module_or_source.empty()) {
      jit_->hydrateAllMetadata();
    } else {
      jit_->hydrateModuleMetadata(module_or_source);
    }
  });

  jit_->setTier0ClosureProvider(
      [this](std::string_view canonical_name, const std::string& module_id) -> void* {
        const bool want_tier0 =
            cfg_.tier_policy == TierPolicy::Tier0Only ||
            cfg_.tier_policy == TierPolicy::Auto ||
            matchesInterpretFilter(canonical_name);
        if (!want_tier0) return nullptr;

        if (void* existing = interp_->getClosureForFunction(canonical_name)) {
          return existing;
        }
        if (auto mod_id = manifest_->findModuleByCanonicalId(module_id)) {
          if (auto err = materializeModuleTier0(*mod_id); !err) {
            return interp_->getClosureForFunction(canonical_name);
          }
        }
        return nullptr;
      });

  if (auto err = jit_->initialize(); err) return err;

  // 6. Initialize HotswapManager & Unix-socket ControlServer + pthread_atfork hooks.
  hotswap_ = std::make_unique<hotswap::HotswapManager>(
      trampolines_.get(), metadata_.get(), reclaimer_.get(), this);

  if (cfg_.enable_control_server) {
    control_ = makeControlServer();
    if (auto err = control_->start(); err) return err;
    demand_compiler_->setSelfControlSocket(control_->socketPath());
  }

  g_active_vm = this;
  registerAtForkHooks();
  if (cfg_.enable_crash_symbolizer) jit::CrashHandler::install();
  initialized_ = true;
  return Error::success();
}

std::unique_ptr<hotswap::ControlServer> LLVMVM::makeControlServer() {
  auto server = std::make_unique<hotswap::ControlServer>(cfg_, metadata_.get(), hotswap_.get());
  server->setDemandCompileCallback([this](const hotswap::DemandCompileRequest& req) {
    return demand_compiler_->handleRpcRequest(req);
  });
  server->setSaveWarmsetCallback(
      [this](const std::string& path, size_t min_modules)
          -> Result<hotswap::SaveWarmsetSummary> {
        if (!initialized_ || !jit_) {
          return Error::make(ErrorCode::InternalError,
                             "cannot save warmset before VM initialize");
        }
        const auto t0 = std::chrono::steady_clock::now();
        jit::WarmsetData ws = jit_->exportWarmset(
            [](std::string_view file_path) { return isTestRegistrationFile(file_path); });
        hotswap::SaveWarmsetSummary summary;
        summary.path = path;
        summary.modules = ws.module_canonical_ids.size();
        summary.symbols = ws.resolved_symbols.size();
        if (summary.modules < min_modules) {
          summary.saved = false;
          summary.elapsed_ms =
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                  .count();
          return summary;
        }
        if (auto err = writeWarmsetDataAtomic(path, ws, cfg_.verbose); err) {
          return err;
        }
        summary.saved = true;
        summary.elapsed_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        return summary;
      });
  server->setSymbolizer(
      [this](uint64_t address) -> std::optional<hotswap::SymbolizedAddress> {
        auto info = jit_->symbols().lookup(static_cast<uintptr_t>(address));
        if (!info) return std::nullopt;
        return hotswap::SymbolizedAddress{std::move(info->symbol), std::move(info->demangled),
                                          std::move(info->module), address - info->start,
                                          info->generation};
      });
  return server;
}

Error LLVMVM::startPassiveControlServer() {
  if (passive_control_) return Error::success();
  if (!initialized_ || control_) {
    return Error::make(ErrorCode::InvalidArgument,
                       "passive control requires an initialized VM without a control thread");
  }
  auto server = makeControlServer();
  server->setPostSwapCallback(
      [this](const std::vector<std::string>& paths, const hotswap::SwapResult& result) {
        appendDeferredSwapCtors(result.deferred_new_ctors);
        // Don't reapply an explicit swap on the next fork, including after rollback.
        std::vector<jit::PreloadedFileStamp> updated;
        for (const auto& path : paths) {
          std::error_code ec;
          auto absolute = std::filesystem::absolute(path, ec);
          if (ec) continue;
          updated.push_back(jit::PreloadedFileStamp::read(absolute.lexically_normal().string()));
        }
        updatePreloadedFileStamps(updated);
      });
  server->setPreloadWarmsetCallback(
      [this](const std::vector<std::string>& paths,
             const std::vector<std::string>& modules,
             const std::vector<std::string>& symbols,
             bool reload_manifest)
          -> Result<hotswap::WarmsetPreloadSummary> {
        bool manifest_reloaded = false;
        const bool should_reload = reload_manifest || dirty_fence_active_;
        if (should_reload) {
          if (!cfg_.manifest_path.empty()) {
            if (auto rerr = reloadManifest(); rerr) return rerr;
            manifest_reloaded = true;
          } else {
            clearExcludedDirtyObjects();
          }
        }

        std::vector<std::string> expanded_files;
        std::error_code ec;
        for (const auto& p : paths) {
          if (std::filesystem::is_directory(p, ec)) {
            auto dir_files = listWarmsetFilesInDir(p);
            expanded_files.insert(expanded_files.end(), dir_files.begin(), dir_files.end());
          } else {
            expanded_files.push_back(p);
          }
        }
        jit::WarmsetData ws;
        if (!expanded_files.empty()) {
          if (auto err = mergeWarmsetFiles(expanded_files, ws); err) return err;
        }
        std::unordered_set<std::string> seen_mods(ws.module_canonical_ids.begin(),
                                                  ws.module_canonical_ids.end());
        std::unordered_set<std::string> seen_syms(ws.resolved_symbols.begin(),
                                                  ws.resolved_symbols.end());
        for (const auto& m : modules) {
          if (seen_mods.insert(m).second) ws.module_canonical_ids.push_back(m);
        }
        for (const auto& s : symbols) {
          if (seen_syms.insert(s).second) ws.resolved_symbols.push_back(s);
        }
        // Automatically top up any modules deferred during --exclude-dirty preload even
        // when the caller invokes `warmset-preload --reload-manifest` without repeating paths.
        if (!dirty_fence_active_ &&
            (!deferred_overlapped_warmset_.module_canonical_ids.empty() ||
             !deferred_overlapped_warmset_.resolved_symbols.empty())) {
          for (const auto& m : deferred_overlapped_warmset_.module_canonical_ids) {
            if (seen_mods.insert(m).second) ws.module_canonical_ids.push_back(m);
          }
          for (const auto& s : deferred_overlapped_warmset_.resolved_symbols) {
            if (seen_syms.insert(s).second) ws.resolved_symbols.push_back(s);
          }
          deferred_overlapped_warmset_ = {};
        }

        if (ws.module_canonical_ids.empty() && ws.resolved_symbols.empty()) {
          return hotswap::WarmsetPreloadSummary{0, 0, 0, 0, 0, 0, 0.0, manifest_reloaded};
        }
        auto st_res = preloadWarmsetData(ws);
        if (!st_res.ok()) return st_res.error();
        const auto& s = st_res.value();
        return hotswap::WarmsetPreloadSummary{
            s.requested_modules,    s.matched_modules, s.materialized_modules,
            s.linked_modules,       s.upgraded_slots,  s.skipped_errors,
            s.elapsed_ms,           manifest_reloaded,
        };
      });
  if (auto err = server->startPassive(); err) return err;
  demand_compiler_->setSelfControlSocket(server->socketPath());
  control_ = std::move(server);
  passive_control_ = true;
  return Error::success();
}

int LLVMVM::passiveControlListenFd() const {
  return passive_control_ ? control_->listenFd() : -1;
}

void LLVMVM::handlePassiveControlClient(int timeout_ms) {
  if (passive_control_) control_->handleIncomingClient(timeout_ms);
}

void LLVMVM::stopPassiveControlServer() {
  if (!passive_control_) return;
  control_->stopPassive();
  control_.reset();
  passive_control_ = false;
}

Error LLVMVM::prepareManifest() {
  manifest_ = std::make_unique<index::ManifestReader>();

  auto recordManifestStat = [&]() {
    manifest_stat_valid_ = false;
    if (cfg_.manifest_path.empty()) return;
    struct stat st {};
    if (stat(cfg_.manifest_path.c_str(), &st) == 0) {
      manifest_stat_valid_ = true;
      manifest_mtime_sec_ = static_cast<int64_t>(st.st_mtim.tv_sec);
      manifest_mtime_nsec_ = static_cast<int64_t>(st.st_mtim.tv_nsec);
      manifest_file_size_ = static_cast<int64_t>(st.st_size);
    }
  };

  if (!cfg_.manifest_path.empty()) {
    if (auto err = manifest_->open(cfg_.manifest_path); err) return err;
    recordManifestStat();
    return Error::success();
  }

  if (cfg_.input_files.empty()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "no manifest or input files specified");
  }

  // Build an automatic temporary manifest for direct `llvmvm run foo.bc bar.o ...` invocations.
  auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count();
  temp_manifest_path_ = "/tmp/llvmvm-auto-" + std::to_string(static_cast<long>(getpid())) +
                        "-" + std::to_string(now_ns) + ".llvmvm.manifest";

  index::IndexOptions idx_opts;
  idx_opts.output_manifest_path = temp_manifest_path_;
  idx_opts.base_dir = std::filesystem::current_path().string();
  idx_opts.entry_symbol = cfg_.entry_symbol.empty() ? "main" : cfg_.entry_symbol;
  idx_opts.compute_reachability = true;
  idx_opts.include_all_direct_objects = true;
  idx_opts.verbose = cfg_.verbose;

  index::ManifestIndexer indexer(idx_opts);
  for (const auto& path : cfg_.input_files) {
    index::LinkerInputItem item;
    item.path = path;
    const bool is_archive =
        path.ends_with(".a") || path.ends_with(".rlib");
    item.is_lazy_lib = is_archive;
    indexer.addInput(std::move(item));
  }
  for (const auto& lib : cfg_.external_libs) {
    indexer.addExternalLib(lib);
  }
  for (const auto& rp : cfg_.rpaths) {
    indexer.addRPath(rp);
  }

  auto stats_res = indexer.buildManifest();
  if (!stats_res.ok()) {
    return stats_res.error();
  }
  cfg_.manifest_path = temp_manifest_path_;
  if (auto err = manifest_->open(temp_manifest_path_); err) return err;
  recordManifestStat();
  return Error::success();
}

Error LLVMVM::loadExternalLibraries() {
  std::string origin_dir;
  if (!cfg_.virtual_exe_path.empty()) {
    origin_dir = parentDirOf(cfg_.virtual_exe_path);
  } else if (manifest_->isOpen() && !manifest_->baseDir().empty()) {
    origin_dir = std::string(manifest_->baseDir());
  } else if (!cfg_.manifest_path.empty()) {
    origin_dir = parentDirOf(cfg_.manifest_path);
  } else {
    origin_dir = std::filesystem::current_path().string();
  }
  shims_->externalLibs().setOriginDir(origin_dir);

  for (const auto& rp : manifest_->getRPaths()) {
    shims_->externalLibs().addRPath(rp);
  }
  for (const auto& rp : cfg_.rpaths) {
    shims_->externalLibs().addRPath(rp);
  }

  auto tryLoad = [&](const std::string& lib) {
    if (auto err = shims_->externalLibs().loadLibrary(lib); err && cfg_.verbose) {
      std::cerr << "[llvmvm] note: could not eagerly dlopen '" << lib
                << "': " << err.message << "\n";
    }
  };
  for (const auto& lib : manifest_->getExternalLibs()) {
    tryLoad(lib);
  }
  for (const auto& lib : cfg_.external_libs) {
    tryLoad(lib);
  }
  return Error::success();
}

bool LLVMVM::matchesInterpretFilter(std::string_view symbol_name) const {
  if (!interpret_filter_re_.has_value()) return false;
  return std::regex_search(symbol_name.begin(), symbol_name.end(), *interpret_filter_re_);
}

Error LLVMVM::materializeModuleTier0(ModuleId id) {
  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    if (tier0_loaded_modules_.contains(id)) {
      return Error::success();
    }
  }

  auto desc_opt = manifest_->getModule(id);
  if (!desc_opt.has_value()) {
    return Error::make(ErrorCode::NotFound,
                       "module ID not found in manifest: " + std::to_string(id));
  }
  const auto& desc = *desc_opt;

  // Native pure-assembly ELF objects cannot be interpreted in IR -> load via Tier 1 JITLink.
  if (desc.kind == index::ManifestModuleKind::NativeElf) {
    return jit_->materializeModule(id);
  }

  // Tier 0 reads the object directly rather than through the JIT's freshness guard.
  if (auto fresh = demand_compiler_->ensureFresh(desc); !fresh.ok()) return fresh.error();

  // Load raw bitcode bytes (direct file, overlay override, or archive member).
  bool using_overlay = false;
  const std::string abs_file_path = resolveModuleSourceFile(desc, &using_overlay);

  std::unique_ptr<llvm::MemoryBuffer> raw_buf;
  if (!using_overlay && (desc.flags & index::kModFlagIsArchiveMember)) {
    const bool is_thin = (desc.flags & index::kModFlagIsThinArchive) != 0;
    auto mem_res = ir::BitcodeLoader::readArchiveMemberBytes(
        abs_file_path, desc.member_name, desc.member_offset, desc.member_size, is_thin);
    if (!mem_res.ok()) return mem_res.error();
    raw_buf = std::move(mem_res.value());
  } else {
    auto buf_or_err = llvm::MemoryBuffer::getFile(abs_file_path);
    if (!buf_or_err) {
      return Error::make(ErrorCode::IOError,
                         "failed to read bitcode file '" + abs_file_path +
                             "': " + buf_or_err.getError().message());
    }
    raw_buf = std::move(*buf_or_err);
  }

  auto ctx = std::make_unique<llvm::LLVMContext>();
  auto loaded_res = ir::BitcodeLoader::loadSubModuleFromMemory(
      raw_buf->getMemBufferRef(), desc.sub_module_index, *ctx, desc.canonical_id);
  if (!loaded_res.ok()) return loaded_res.error();
  auto loaded = std::move(loaded_res.value());

  // Extract metadata before running lowering passes.
  auto meta = ir::extractModuleMetadata(
      *loaded.module, desc.canonical_id, loaded.bitcode_sha256);

  if (auto err = ir::runLowerLTOIntrinsicsPass(*loaded.module); err) {
    return err;
  }

  // Preserve any already-allocated globals (e.g. from cross-module common/weak bindings).
  auto preserved = metadata_->collectPreservedGlobals(desc.canonical_id, meta, false);

  auto reg_res = interp_->registerModule(
      desc.canonical_id, std::move(ctx), std::move(loaded.module), /*generation=*/1, preserved);
  if (!reg_res.ok()) return reg_res.error();
  auto reg = std::move(reg_res.value());

  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    tier0_loaded_modules_.insert(id);
    if (reg.resource_handle != hotswap::kInvalidResourceHandle) {
      tier0_resource_handles_.insert(reg.resource_handle);
    }
    module_id_to_file_path_[desc.canonical_id] = abs_file_path;
    module_id_to_sub_index_[desc.canonical_id] = desc.sub_module_index;
  }

  metadata_->registerModule(meta);

  // Wire every interpreted function through a canonical TrampolineTable stub and publish
  // the stub address in JITEngine so Tier 1 / native ELF modules call seamlessly into Tier 0.
  for (const auto& [canonical_name, closure_addr] : reg.function_closures) {
    auto slot_res = trampolines_->getOrCreateSlot(canonical_name, closure_addr);
    if (!slot_res.ok()) return slot_res.error();
    SlotId slot = slot_res.value();
    trampolines_->setTarget(slot, closure_addr);
    void* stub = trampolines_->getStubAddr(slot);
    if (auto err = jit_->defineAbsoluteSymbol(canonical_name, stub); err) {
      return err;
    }
    metadata_->updateSymbolBinding(
        canonical_name, slot, stub, closure_addr, Tier::Tier0Interp, /*generation=*/1);
  }

  // Publish interpreter-allocated globals so JIT / native modules share the exact same addresses.
  for (const auto& [global_name, global_addr] : reg.allocated_globals) {
    if (auto err = jit_->defineAbsoluteSymbol(global_name, global_addr); err) {
      return err;
    }
    metadata_->updateSymbolBinding(
        global_name, kInvalidSlotId, global_addr, global_addr, Tier::Tier0Interp, /*generation=*/1);
  }

  for (const auto& [prio, ctor_sym] : reg.ctors) {
    jit::CtorRecord rec;
    rec.priority = prio;
    rec.link_order = desc.link_order;
    rec.module_id = id;
    rec.symbol_name = ctor_sym;
    init_runner_->addConstructor(std::move(rec));
  }

  return Error::success();
}

Error LLVMVM::materializeModuleForActivePolicy(ModuleId id) {
  auto desc_opt = manifest_->getModule(id);
  if (!desc_opt.has_value()) {
    return Error::make(ErrorCode::NotFound,
                       "module ID not found: " + std::to_string(id));
  }
  const auto& desc = *desc_opt;
  if (desc.kind == index::ManifestModuleKind::NativeElf ||
      cfg_.tier_policy == TierPolicy::Tier1Only) {
    return jit_->materializeModule(id);
  }
  return materializeModuleTier0(id);
}

void* LLVMVM::resolveGuestOrExternalSymbol(std::string_view name) {
  // 1. Check built-in VM runtime shims (emutls, vm_dlsym, vm_dlopen, __cxa_atexit, __dso_handle, etc.).
  if (auto shim = shims_->lookupRuntimeShim(name); shim.has_value()) {
    return *shim;
  }

  // 2. Check already-allocated TrampolineTable slots (canonical function addresses).
  //    If a slot was pre-allocated by JITEngine::addPreparedLinkGraph() with target == nullptr
  //    (graph not yet lazily emitted by ORC), force JITLink emission via jit_->lookupCanonical()
  //    so the slot target is populated before returning StubAddr!
  if (auto slot = trampolines_->lookupSlot(name); slot.has_value()) {
    if (trampolines_->getTarget(*slot) == nullptr) {
      auto jit_res = jit_->lookupCanonical(name);
      if (!jit_res.ok()) {
        std::cerr << "[llvmvm] lookupCanonical('" << name
                  << "') failed: " << jit_res.error().message << "\n";
      }
      if (trampolines_->getTarget(*slot) == nullptr) {
        const std::string body_name = makeVersionedBodyName(name, 1);
        auto body_res = jit_->lookupCanonical(body_name);
        if (!body_res.ok()) {
          std::cerr << "[llvmvm] lookupCanonical('" << body_name
                    << "') failed: " << body_res.error().message << "\n";
        }
      }
      if (jit_res.ok() && jit_res.value() != nullptr &&
          trampolines_->getTarget(*slot) != nullptr) {
        return jit_res.value();
      }
    }
    if (trampolines_->getTarget(*slot) != nullptr) {
      return trampolines_->getStubAddr(*slot);
    }
  }

  // 3. Check already-bound symbols in MetadataStore (globals, vtables, materialized functions).
  if (auto sym = metadata_->getSymbol(name);
      sym.has_value() && sym->canonical_addr != nullptr) {
    if (sym->kind != SymbolKind::Function || sym->current_impl_addr != nullptr) {
      return sym->canonical_addr;
    }
  }

  // 4. Guest-first manifest lookup (triggers lazy materialization of the defining module).
  if (auto found = manifest_->lookupSymbol(name); found.has_value()) {
    const bool force_tier0 =
        cfg_.tier_policy == TierPolicy::Tier0Only ||
        cfg_.tier_policy == TierPolicy::Auto ||
        matchesInterpretFilter(name);

    if (force_tier0) {
      auto desc = manifest_->getModule(found->module_id);
      if (desc.has_value() && desc->kind != index::ManifestModuleKind::NativeElf) {
        if (auto err = materializeModuleTier0(found->module_id); !err) {
          if (auto slot = trampolines_->lookupSlot(name); slot.has_value()) {
            return trampolines_->getStubAddr(*slot);
          }
          if (auto sym = metadata_->getSymbol(name); sym.has_value() && sym->canonical_addr) {
            return sym->canonical_addr;
          }
        }
      }
    }

    auto jit_res = jit_->lookupCanonical(name);
    if (jit_res.ok() && jit_res.value() != nullptr) {
      return jit_res.value();
    }
    if (!jit_res.ok()) {
      std::cerr << "[llvmvm] lookupCanonical('" << name
                << "') failed: " << jit_res.error().message << "\n";
    }
  }

  // 5. Strict guest-first fallback: resolve ONLY from the declared Guest External Library Pool.
  return shims_->externalLibs().resolveSymbol(name);
}

void LLVMVM::handleTierUpRequest(std::string_view canonical_name,
                                 const std::string& module_id) {
  auto slot_opt = trampolines_->lookupSlot(canonical_name);
  if (!slot_opt.has_value()) return;

  // Materialize Tier 1 native code and atomically promote the trampoline dispatch slot.
  auto res = materializeSymbolForTier(canonical_name, Tier::Tier1Jit);
  if (!res.ok() || res.value() == nullptr) {
    if (cfg_.verbose) {
      std::cerr << "[llvmvm] tier-up skipped for '" << canonical_name
                << "' (" << module_id << "): " << res.error().message << "\n";
    }
    return;
  }

  SlotId slot = *slot_opt;
  void* stub = trampolines_->getStubAddr(slot);
  void* tier1_body = res.value();
  trampolines_->setTarget(slot, tier1_body);

  GenerationId gen = 1;
  if (auto sym = metadata_->getSymbol(canonical_name); sym.has_value()) {
    gen = sym->generation;
  }
  metadata_->updateSymbolBinding(
      canonical_name, slot, stub, tier1_body, Tier::Tier1Jit, gen);

  if (cfg_.verbose) {
    std::cerr << "[llvmvm] tiered up '" << canonical_name
              << "' -> Tier 1 (" << tier1_body << ")\n";
  }
}

Result<int> LLVMVM::runMain(int argc, char** argv, MainTimings* timings) {
  if (!initialized_) {
    if (auto err = initialize(); err) return err;
  }

  // 1. Materialize and execute static constructors in strict (priority, link_order) order.
  //    In Chromium test binaries, prune unrelated *_unittest/*_browsertest/*_apitest ctors
  //    for --gtest_filter runs and for child subprocesses (--type=zygote/renderer/gpu/utility).
  //    If the parent zygote already executed runtime constructors via --checkpoint-after-ctors,
  //    subtract `checkpointed_ctor_modules_` so only remaining (e.g. test-registration) ctors run.
  using Clock = std::chrono::steady_clock;
  const auto start = timings ? Clock::now() : Clock::time_point{};
  auto allowed_ctors = computeAllowedCtorModules(*manifest_, cfg_, argc, argv);
  if (!checkpointed_ctor_modules_.empty()) {
    if (!allowed_ctors.has_value()) {
      std::unordered_set<ModuleId> remaining;
      for (const auto& c : manifest_->getConstructors()) {
        if (!checkpointed_ctor_modules_.contains(c.module_id)) {
          remaining.insert(c.module_id);
        }
      }
      allowed_ctors = std::move(remaining);
    } else {
      for (ModuleId mid : checkpointed_ctor_modules_) {
        allowed_ctors->erase(mid);
      }
    }
  }
  const auto* allowed_ptr = allowed_ctors.has_value() ? &(*allowed_ctors) : nullptr;
  const bool need_ctor_load = !allowed_ptr || !allowed_ptr->empty();
  if (need_ctor_load) {
    if (cfg_.tier_policy == TierPolicy::Tier1Only) {
      if (auto err = jit_->materializeConstructors(init_runner_.get(), allowed_ptr); err) {
        return err;
      }
    } else {
      for (const auto& ctor : manifest_->getConstructors()) {
        if (allowed_ptr && !allowed_ptr->contains(ctor.module_id)) continue;
        if (auto err = materializeModuleForActivePolicy(ctor.module_id); err) {
          return err;
        }
      }
    }
  }

  const auto loaded = timings ? Clock::now() : Clock::time_point{};
  if (auto err = init_runner_->runPendingConstructors(
          [this](const std::string& sym) -> void* {
            return resolveGuestOrExternalSymbol(sym);
          });
      err) {
    return err;
  }

  // Constructors introduced by pre-main swaps have no entry in the original manifest.
  // Their trampoline addresses persist in the server, but run once per forked child.
  for (auto ctor : deferred_swap_ctors_) ctor();
  deferred_swap_ctors_.clear();
  if (timings) {
    timings->ctor_load_ms = std::chrono::duration<double, std::milli>(loaded - start).count();
    timings->ctor_run_ms = std::chrono::duration<double, std::milli>(Clock::now() - loaded).count();
  }

  // 2. Locate and materialize the entry symbol (`main` by default).
  std::string entry_sym = cfg_.entry_symbol;
  if (entry_sym.empty()) {
    entry_sym = std::string(manifest_->entrySymbol());
    if (entry_sym.empty()) entry_sym = "main";
  }

  void* entry_addr = resolveGuestOrExternalSymbol(entry_sym);
  if (!entry_addr) {
    return Error::make(ErrorCode::NotFound,
                       "entry symbol '" + entry_sym + "' could not be resolved");
  }

  // Update process descriptor so `llvmvm-ctl ps` reflects initialized modules before main() blocks.
  if (control_) {
    control_->updateProcessDescriptor();
  }

  // 3. Build guest argv array (if cfg_.guest_argv provided, prefer it over raw main args).
  std::vector<char*> argv_ptrs;
  int guest_argc = argc;
  char** guest_argv = argv;
  if (!cfg_.guest_argv.empty()) {
    argv_ptrs.reserve(cfg_.guest_argv.size() + 1);
    for (auto& s : cfg_.guest_argv) {
      argv_ptrs.push_back(s.data());
    }
    argv_ptrs.push_back(nullptr);
    guest_argc = static_cast<int>(cfg_.guest_argv.size());
    guest_argv = argv_ptrs.data();
  }

  // Invoke via canonical address (works uniformly for Tier 1 JIT body, Tier 0 libffi closure,
  // and 0/2/3-arg `main` under x86_64 SysV ABI).
  using MainFn = int (*)(int, char**, char**);
  auto entry_fn = reinterpret_cast<MainFn>(entry_addr);
  const auto entered = timings ? Clock::now() : Clock::time_point{};
  int exit_code = entry_fn(guest_argc, guest_argv, environ);
  if (timings) {
    timings->guest_ms = std::chrono::duration<double, std::milli>(Clock::now() - entered).count();
  }
  return exit_code;
}

void LLVMVM::shutdown() {
  if (!initialized_) return;
  if (shims_) {
    shims_->runExitHandlers();
  }
  stopPassiveControlServer();
  if (control_) {
    control_->stop();
  }
  if (!temp_manifest_path_.empty()) {
    std::error_code ec;
    std::filesystem::remove(temp_manifest_path_, ec);
    temp_manifest_path_.clear();
  }
  if (g_active_vm == this) {
    g_active_vm = nullptr;
  }
  jit::CrashHandler::uninstall();
  initialized_ = false;
}

Result<jit::WarmsetPreloadStats> LLVMVM::preloadWarmsetFile(const std::string& path) {
  return preloadWarmsetFiles({path});
}

Result<jit::WarmsetPreloadStats> LLVMVM::preloadWarmsetFiles(
    const std::vector<std::string>& paths) {
  if (auto err = initialize(); err) return err;
  jit::WarmsetData ws;
  if (auto err = mergeWarmsetFiles(paths, ws); err) return err;
  return preloadWarmsetData(ws);
}

Result<jit::WarmsetPreloadStats> LLVMVM::preloadWarmsetData(const jit::WarmsetData& ws) {
  if (auto err = initialize(); err) return err;
  if (dirty_fence_active_) {
    std::unordered_set<std::string> seen_mods(
        deferred_overlapped_warmset_.module_canonical_ids.begin(),
        deferred_overlapped_warmset_.module_canonical_ids.end());
    for (const auto& m : ws.module_canonical_ids) {
      if (seen_mods.insert(m).second) {
        deferred_overlapped_warmset_.module_canonical_ids.push_back(m);
      }
    }
    std::unordered_set<std::string> seen_syms(
        deferred_overlapped_warmset_.resolved_symbols.begin(),
        deferred_overlapped_warmset_.resolved_symbols.end());
    for (const auto& s : ws.resolved_symbols) {
      if (seen_syms.insert(s).second) {
        deferred_overlapped_warmset_.resolved_symbols.push_back(s);
      }
    }
  }
  return jit_->preloadWarmset(ws);
}

Result<size_t> LLVMVM::setExcludedDirtyObjectsFromFile(const std::string& path) {
  if (auto err = initialize(); err) return err;
  std::ifstream in(path);
  if (!in) {
    return Error::make(ErrorCode::IOError,
                       "failed to open --exclude-dirty file '" + path + "'");
  }
  std::unordered_set<std::string> dirty_rel_objs;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string_view sv = util::trim(line);
    if (sv.empty() || sv.front() == '#') continue;
    if (size_t tab = sv.find('\t'); tab != std::string_view::npos) {
      sv = util::trim(sv.substr(0, tab));
    }
    if (sv.empty()) continue;
    std::string norm = util::normalizePath(sv);
    while (norm.starts_with("./")) norm.erase(0, 2);
    if (!norm.empty()) dirty_rel_objs.insert(std::move(norm));
  }
  size_t fenced = jit_->setExcludedDirtyObjects(dirty_rel_objs);
  dirty_fence_active_ = !dirty_rel_objs.empty();
  return fenced;
}

void LLVMVM::clearExcludedDirtyObjects() {
  dirty_fence_active_ = false;
  if (jit_) jit_->clearExcludedDirtyObjects();
}

Error LLVMVM::reloadManifest() {
  if (!initialized_) {
    return Error::make(ErrorCode::InternalError, "reloadManifest: VM not initialized");
  }
  if (cfg_.manifest_path.empty()) {
    return Error::make(ErrorCode::InvalidArgument, "reloadManifest: no manifest path configured");
  }
  struct stat st {};
  const bool has_st = (stat(cfg_.manifest_path.c_str(), &st) == 0);

  auto new_manifest = std::make_unique<index::ManifestReader>();
  if (auto err = new_manifest->open(cfg_.manifest_path); err) return err;

  if (auto err = jit_->reloadManifest(new_manifest.get(), cfg_.manifest_path); err) {
    return err;
  }

  if (demand_compiler_) {
    demand_compiler_->setManifest(new_manifest.get());
  }
  manifest_ = std::move(new_manifest);
  if (has_st) {
    manifest_stat_valid_ = true;
    manifest_mtime_sec_ = static_cast<int64_t>(st.st_mtim.tv_sec);
    manifest_mtime_nsec_ = static_cast<int64_t>(st.st_mtim.tv_nsec);
    manifest_file_size_ = static_cast<int64_t>(st.st_size);
  }
  dirty_fence_active_ = false;
  ++manifest_reload_count_;
  return Error::success();
}

jit::WarmsetData LLVMVM::descendantWarmset(const std::unordered_set<ModuleId>& modules) const {
  jit::WarmsetData ws;
  if (!manifest_) return ws;
  for (ModuleId id : modules) {
    auto desc = manifest_->getModule(id);
    if (desc && !isTestRegistrationFile(desc->file_path)) {
      ws.module_canonical_ids.push_back(std::move(desc->canonical_id));
    }
  }
  std::sort(ws.module_canonical_ids.begin(), ws.module_canonical_ids.end());
  return ws;
}

Error LLVMVM::runRuntimeConstructorsCheckpoint() {
  if (!initialized_) {
    if (auto err = initialize(); err) return err;
  }
  const auto ctors = manifest_->getConstructors();
  if (ctors.empty()) return Error::success();

  // Partition into runtime-only constructors (priority < 65535 or non-test-registration TUs),
  // strictly excluding *_unittest / *_browsertest / *_apitest test-registration ctors.
  std::unordered_set<ModuleId> runtime_mods;
  jit::WarmsetData ctor_ws;
  for (const auto& c : ctors) {
    auto desc = manifest_->getModule(c.module_id);
    if (c.priority < 65535 || !desc.has_value() || !isTestRegistrationFile(desc->file_path)) {
      if (runtime_mods.insert(c.module_id).second && desc.has_value()) {
        ctor_ws.module_canonical_ids.push_back(desc->canonical_id);
      }
    }
  }
  if (runtime_mods.empty()) return Error::success();

  // Preload & stamp runtime ctor modules first so --hotswap-on-stale tracks edits to them too.
  if (!ctor_ws.module_canonical_ids.empty()) {
    (void)jit_->preloadWarmset(ctor_ws);
  }

  if (cfg_.tier_policy == TierPolicy::Tier1Only) {
    if (auto err = jit_->materializeConstructors(init_runner_.get(), &runtime_mods); err) {
      return err;
    }
  } else {
    for (const auto& ctor : ctors) {
      if (!runtime_mods.contains(ctor.module_id)) continue;
      if (auto err = materializeModuleForActivePolicy(ctor.module_id); err) {
        return err;
      }
    }
  }

  if (auto err = init_runner_->runPendingConstructors(
          [this](const std::string& sym) -> void* {
            return resolveGuestOrExternalSymbol(sym);
          });
      err) {
    return err;
  }

  checkpointed_ctor_modules_ = std::move(runtime_mods);
  // Stamp any transitive helper modules pulled in during constructor execution so
  // --hotswap-on-stale tracks edits to them too.
  jit_->stampLoadedModules();
  if (cfg_.verbose) {
    std::cerr << "[llvmvm:zygote] checkpointed " << checkpointed_ctor_modules_.size()
              << " runtime ctor module(s) (" << init_runner_->executedCount()
              << " ctor(s) executed)\n";
  }
  return Error::success();
}

Error LLVMVM::recordWarmsetToDir(const std::string& dir, ProcessRole role_hint) const {
  if (dir.empty()) return Error::success();
  // Read live /proc/self/cmdline so children forked by an inner zygote (which rewrite
  // argv via SetProcessTitleFromCommandLine) report their true role (e.g. renderer).
  ProcessRole effective_role =
      (role_hint != ProcessRole::Standalone) ? role_hint : cfg_.role;
  {
    std::ifstream f("/proc/self/cmdline", std::ios::binary);
    if (f) {
      std::string raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      std::vector<std::string> live_argv;
      size_t start = 0;
      for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\0' || raw[i] == ' ' || raw[i] == '\t') {
          if (i > start) live_argv.push_back(raw.substr(start, i - start));
          start = i + 1;
        }
      }
      if (start < raw.size()) live_argv.push_back(raw.substr(start));
      ProcessRole live_role = detectProcessRole(live_argv, /*is_chrome_launcher=*/false);
      if (live_role == ProcessRole::Renderer || live_role == ProcessRole::Gpu ||
          live_role == ProcessRole::Utility || live_role == ProcessRole::Zygote) {
        effective_role = live_role;
      }
    }
  }
  const std::string out_path =
      (std::filesystem::path(dir) /
       (std::string(processRoleToString(effective_role)) + "_" +
        std::to_string(static_cast<long>(getpid())) + ".warmset"))
          .string();
  return saveWarmsetFile(out_path, /*min_bitcode_modules=*/1);
}

namespace {

Error writeWarmsetDataAtomic(const std::string& path,
                             const jit::WarmsetData& ws,
                             bool verbose) {
  std::filesystem::path out_p(path);
  std::error_code ec;
  if (!out_p.parent_path().empty()) {
    std::filesystem::create_directories(out_p.parent_path(), ec);
  }
  const std::string tmp_path = path + ".tmp." + std::to_string(static_cast<long>(getpid()));
  {
    std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
    if (!out) {
      return Error::make(ErrorCode::IOError,
                         "failed to create temporary warmset file '" + tmp_path + "'");
    }
    out << "LLVMWS01\n";
    for (const auto& id : ws.module_canonical_ids) {
      out << "M " << id << "\n";
    }
    for (const auto& sym : ws.resolved_symbols) {
      out << "S " << sym << "\n";
    }
    out.flush();
    if (!out.good()) {
      out.close();
      std::filesystem::remove(tmp_path, ec);
      return Error::make(ErrorCode::IOError,
                         "failed writing temporary warmset file '" + tmp_path + "'");
    }
  }
  std::filesystem::rename(tmp_path, path, ec);
  if (ec) {
    std::filesystem::remove(tmp_path, ec);
    return Error::make(ErrorCode::IOError,
                       "failed to atomically rename warmset file to '" + path +
                           "': " + ec.message());
  }
  if (verbose) {
    std::cerr << "[llvmvm] saved warmset '" << path << "' ("
              << ws.module_canonical_ids.size() << " modules, "
              << ws.resolved_symbols.size() << " symbols)\n";
  }
  return Error::success();
}

}  // namespace

Error LLVMVM::saveWarmsetFile(const std::string& path, size_t min_bitcode_modules) const {
  if (!initialized_ || !jit_) {
    return Error::make(ErrorCode::InternalError, "cannot save warmset before VM initialize");
  }
  jit::WarmsetData ws = jit_->exportWarmset(
      [](std::string_view file_path) { return isTestRegistrationFile(file_path); });
  if (ws.module_canonical_ids.size() < min_bitcode_modules) {
    if (cfg_.verbose) {
      std::cerr << "[llvmvm] skipping warmset save (" << ws.module_canonical_ids.size()
                << " < " << min_bitcode_modules << " modules)\n";
    }
    return Error::success();
  }
  return writeWarmsetDataAtomic(path, ws, cfg_.verbose);
}

Error LLVMVM::saveWarmsetDeltaFile(const std::string& path,
                                   const std::unordered_set<ModuleId>& baseline_loaded,
                                   size_t min_new_modules) const {
  if (!initialized_ || !jit_) {
    return Error::make(ErrorCode::InternalError, "cannot save warmset delta before VM initialize");
  }
  jit::WarmsetData ws = jit_->exportWarmsetDelta(
      baseline_loaded,
      [](std::string_view file_path) { return isTestRegistrationFile(file_path); });
  if (ws.module_canonical_ids.size() < min_new_modules) {
    return Error::success();
  }
  return writeWarmsetDataAtomic(path, ws, cfg_.verbose);
}

void LLVMVM::refreshDemandCompiler() const {
  demand_compiler_->refreshDirtyList();
}

bool LLVMVM::isWarmsetStale() const {
  return isManifestStale() || (jit_ && jit_->hasStalePreloadedFiles());
}

bool LLVMVM::isManifestStale() const {
  if (manifest_stat_valid_ && !cfg_.manifest_path.empty()) {
    struct stat st {};
    if (stat(cfg_.manifest_path.c_str(), &st) != 0) return true;
    if (static_cast<int64_t>(st.st_mtim.tv_sec) != manifest_mtime_sec_ ||
        static_cast<int64_t>(st.st_mtim.tv_nsec) != manifest_mtime_nsec_ ||
        static_cast<int64_t>(st.st_size) != manifest_file_size_) {
      return true;
    }
  }
  return false;
}

std::vector<jit::StalePreloadedFile> LLVMVM::collectStalePreloadedFiles() const {
  return jit_->collectStalePreloadedFiles();
}

void LLVMVM::updatePreloadedFileStamps(const std::vector<jit::PreloadedFileStamp>& updated) {
  jit_->updatePreloadedFileStamps(updated);
}

void LLVMVM::appendDeferredSwapCtors(const std::vector<void (*)()>& ctors) {
  for (auto ctor : ctors) {
    if (ctor && std::find(deferred_swap_ctors_.begin(), deferred_swap_ctors_.end(), ctor) ==
                    deferred_swap_ctors_.end()) {
      deferred_swap_ctors_.push_back(ctor);
    }
  }
}

void LLVMVM::resetForForkedChild(std::vector<std::string> guest_argv, ProcessRole role) {
  // The atfork hook already closed the listener. Never publish the parent's descriptor.
  if (passive_control_) {
    control_.reset();
    passive_control_ = false;
  }
  cfg_.guest_argv = std::move(guest_argv);
  cfg_.role = role;
  if (const char* env_sess = std::getenv("LLVMVM_SESSION"); env_sess && *env_sess) {
    cfg_.session_id = env_sess;
  }
  if (cfg_.enable_object_cache && !cfg_.object_cache_dir.empty()) {
    setenv("LLVMVM_CACHE_DIR", cfg_.object_cache_dir.c_str(), 0);
  }
  if (!cfg_.obj_overlay_dir.empty()) {
    setenv("LLVMVM_OBJ_OVERLAY_DIR", cfg_.obj_overlay_dir.c_str(), 0);
  }
  init_runner_ = std::make_unique<jit::InitRunner>();
  g_active_vm = this;
}

std::string LLVMVM::resolveModuleIdForSwap(
    const hotswap::SwapModuleInput& input,
    const hotswap::ModuleMetadataExtract& extract) const {
  if (!input.module_id.empty()) {
    if (jit_) jit_->hydrateModuleMetadata(input.module_id);
    if (auto resolved = metadata_->resolveModuleId(input.module_id, "", {})) {
      return *resolved;
    }
    return input.module_id;
  }

  // 1. Targeted hydration + O(1) match by source file path (avoids listModules() full scan).
  if (!extract.provenance.source_file.empty()) {
    if (jit_) {
      jit_->hydrateModuleMetadata(extract.provenance.source_file);
      const auto fname = std::filesystem::path(extract.provenance.source_file).filename().string();
      if (!fname.empty() && fname != extract.provenance.source_file) {
        jit_->hydrateModuleMetadata(fname);
      }
    }
    if (auto resolved = metadata_->resolveModuleId(
            "", extract.provenance.source_file, {})) {
      return *resolved;
    }
  }

  // 2. Match by canonical file path in manifest (and hydrate just that module).
  //    Also map overlay paths back to their manifest-relative path and check preloaded
  //    entries so `-g0` overlay / thin-archive swaps resolve in O(1).
  if (auto mod_id = manifest_->findModuleByFilePath(input.bitcode_path, input.sub_module_index)) {
    if (auto desc = manifest_->getModule(*mod_id)) {
      if (jit_) jit_->hydrateModuleMetadata(desc->canonical_id);
      return desc->canonical_id;
    }
  }
  if (!cfg_.obj_overlay_dir.empty()) {
    std::error_code oec;
    auto abs_ov = std::filesystem::absolute(cfg_.obj_overlay_dir, oec);
    auto abs_in = std::filesystem::absolute(input.bitcode_path, oec);
    std::string ov_str = oec ? cfg_.obj_overlay_dir : abs_ov.lexically_normal().string();
    std::string in_str = oec ? input.bitcode_path : abs_in.lexically_normal().string();
    std::string rel = util::makeRelativeIfUnder(ov_str, in_str);
    if (!rel.empty() && rel != "." && rel[0] != '/' && !rel.starts_with("..")) {
      if (auto mod_id = manifest_->findModuleByFilePath(rel, input.sub_module_index)) {
        if (auto desc = manifest_->getModule(*mod_id)) {
          if (jit_) jit_->hydrateModuleMetadata(desc->canonical_id);
          return desc->canonical_id;
        }
      }
    }
  }
  if (jit_) {
    if (auto preloaded_id =
            jit_->findModuleBySourcePath(input.bitcode_path, input.sub_module_index)) {
      jit_->hydrateModuleMetadata(*preloaded_id);
      return *preloaded_id;
    }
  }

  // 3. Match by symbol overlap against already-loaded modules (do NOT trigger hydrate("")!).
  if (auto resolved = metadata_->resolveModuleId(
          "", extract.provenance.source_file, extract.symbols)) {
    return *resolved;
  }

  return input.bitcode_path + "#" + std::to_string(input.sub_module_index);
}

Result<hotswap::ModuleMetadataExtract> LLVMVM::inspectCandidateBitcode(
    const hotswap::SwapModuleInput& input) {
  llvm::LLVMContext ctx;
  auto loaded_res = ir::BitcodeLoader::loadModulesFromFile(input.bitcode_path, ctx);
  if (!loaded_res.ok()) return loaded_res.error();
  auto& mods = loaded_res.value();
  if (input.sub_module_index >= mods.size()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "sub_module_index " + std::to_string(input.sub_module_index) +
                           " out of range for '" + input.bitcode_path + "'");
  }

  auto& target = mods[input.sub_module_index];
  std::string tentative_id = input.module_id.empty()
                                 ? (input.bitcode_path + "#" + std::to_string(input.sub_module_index))
                                 : input.module_id;
  auto extract = ir::extractModuleMetadata(*target.module, tentative_id, target.bitcode_sha256);

  // Auto-resolve module_id to match the currently loaded module if caller omitted it.
  std::string resolved_id = resolveModuleIdForSwap(input, extract);
  if (resolved_id != tentative_id) {
    extract.provenance.module_id = resolved_id;
    for (auto& sym : extract.symbols) {
      sym.module_id = resolved_id;
    }
  }
  return extract;
}

Result<std::vector<hotswap::ModuleMetadataExtract>> LLVMVM::inspectAllCandidateSubModules(
    const hotswap::SwapModuleInput& input) {
  llvm::LLVMContext ctx;
  auto loaded_res = ir::BitcodeLoader::loadModulesFromFile(input.bitcode_path, ctx);
  if (!loaded_res.ok()) return loaded_res.error();
  auto& mods = loaded_res.value();

  std::vector<hotswap::ModuleMetadataExtract> out;
  out.reserve(mods.size());
  for (size_t i = 0; i < mods.size(); ++i) {
    auto& target = mods[i];
    hotswap::SwapModuleInput sub_in = input;
    sub_in.sub_module_index = static_cast<uint32_t>(i);
    if (i > 0 && !input.module_id.empty()) {
      auto hash_pos = input.module_id.rfind('#');
      if (hash_pos != std::string::npos) {
        sub_in.module_id = input.module_id.substr(0, hash_pos + 1) + std::to_string(i);
      } else {
        sub_in.module_id.clear();
      }
    }

    std::string tentative_id = !sub_in.module_id.empty()
                                   ? sub_in.module_id
                                   : (input.bitcode_path + "#" + std::to_string(i));
    auto extract = ir::extractModuleMetadata(*target.module, tentative_id, target.bitcode_sha256);

    std::string resolved_id = resolveModuleIdForSwap(sub_in, extract);
    if (resolved_id != tentative_id) {
      extract.provenance.module_id = resolved_id;
      for (auto& sym : extract.symbols) {
        sym.module_id = resolved_id;
      }
    }
    out.push_back(std::move(extract));
  }
  return out;
}

Result<hotswap::CompiledSwapArtifact> LLVMVM::compileSwapCandidate(
    const hotswap::SwapModuleInput& input,
    GenerationId new_generation,
    const std::unordered_map<std::string, void*>& preserved_globals,
    std::optional<Tier> target_tier) {
  Tier effective_tier = target_tier.value_or(
      cfg_.tier_policy == TierPolicy::Tier0Only ? Tier::Tier0Interp : Tier::Tier1Jit);

  if (effective_tier == Tier::Tier1Jit) {
    jit::SwapCompileTimings jtimings;
    auto res = jit_->compileModuleForSwap(
        input, new_generation, preserved_globals, /*codegen_opt_level=*/-1, &jtimings);
    if (res.ok()) {
      auto& art = res.value();
      art.timings.load_ms = jtimings.read_ms + jtimings.load_ms;
      art.timings.meta_ms = jtimings.meta_ms;
      art.timings.passes_ms = jtimings.passes_ms;
      art.timings.codegen_ms = jtimings.codegen_ms;
      art.timings.jitlink_ms = jtimings.normalize_ms + jtimings.jitlink_ms;
      art.timings.lookup_ms = jtimings.lookup_ms;
      art.timings.compile_ms = jtimings.total_ms;
      std::lock_guard<std::mutex> lk(vm_mu_);
      module_id_to_file_path_[art.module_id] = input.bitcode_path;
      module_id_to_sub_index_[art.module_id] = input.sub_module_index;
    }
    return res;
  }

  // Tier 0 swap path: load new bitcode into IRInterpreter preserving mutable globals.
  auto ctx = std::make_unique<llvm::LLVMContext>();
  auto loaded_res = ir::BitcodeLoader::loadModulesFromFile(input.bitcode_path, *ctx);
  if (!loaded_res.ok()) return loaded_res.error();
  auto& mods = loaded_res.value();
  if (input.sub_module_index >= mods.size()) {
    return Error::make(ErrorCode::InvalidArgument, "sub_module_index out of range");
  }

  auto& chosen = mods[input.sub_module_index];
  std::string mod_id = input.module_id;
  if (mod_id.empty()) {
    auto probe = ir::extractModuleMetadata(*chosen.module, input.bitcode_path, chosen.bitcode_sha256);
    mod_id = resolveModuleIdForSwap(input, probe);
  }

  auto extract = ir::extractModuleMetadata(*chosen.module, mod_id, chosen.bitcode_sha256);
  extract.provenance.generation = new_generation;
  if (auto err = ir::runLowerLTOIntrinsicsPass(*chosen.module); err) return err;

  auto reg_res = interp_->registerModule(
      mod_id, std::move(ctx), std::move(chosen.module), new_generation, preserved_globals);
  if (!reg_res.ok()) return reg_res.error();
  auto reg = std::move(reg_res.value());

  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    if (reg.resource_handle != hotswap::kInvalidResourceHandle) {
      tier0_resource_handles_.insert(reg.resource_handle);
    }
    module_id_to_file_path_[mod_id] = input.bitcode_path;
    module_id_to_sub_index_[mod_id] = input.sub_module_index;
  }

  hotswap::CompiledSwapArtifact artifact;
  artifact.module_id = mod_id;
  artifact.generation = new_generation;
  artifact.metadata = std::move(extract);
  artifact.resource_handle = reg.resource_handle;
  for (const auto& [canonical_name, closure_addr] : reg.function_closures) {
    artifact.compiled_functions.emplace_back(canonical_name, closure_addr, Tier::Tier0Interp);
  }
  for (const auto& [global_name, global_addr] : reg.allocated_globals) {
    if (!preserved_globals.contains(global_name)) {
      (void)jit_->defineAbsoluteSymbol(global_name, global_addr);
    }
  }
  for (const auto& [prio, ctor_sym] : reg.ctors) {
    (void)prio;
    if (void* fn = interp_->getClosureForFunction(ctor_sym)) {
      artifact.new_ctors.push_back(reinterpret_cast<void (*)()>(fn));
    }
  }
  return artifact;
}

std::vector<Result<hotswap::CompiledSwapArtifact>> LLVMVM::compileSwapCandidatesBatch(
    const std::vector<hotswap::SwapCompileCandidateRequest>& requests,
    bool parallel) {
  std::vector<Result<hotswap::CompiledSwapArtifact>> results;
  if (requests.empty()) return results;
  results.reserve(requests.size());

  std::vector<size_t> tier1_indices;
  std::vector<jit::SwapCompileRequest> tier1_reqs;
  tier1_indices.reserve(requests.size());
  tier1_reqs.reserve(requests.size());

  std::vector<std::optional<Result<hotswap::CompiledSwapArtifact>>> out(requests.size());
  for (size_t i = 0; i < requests.size(); ++i) {
    const auto& r = requests[i];
    Tier effective_tier = r.target_tier.value_or(
        cfg_.tier_policy == TierPolicy::Tier0Only ? Tier::Tier0Interp : Tier::Tier1Jit);
    if (effective_tier == Tier::Tier1Jit) {
      jit::SwapCompileRequest jr;
      jr.input = r.input;
      jr.new_generation = r.new_generation;
      jr.preserved_globals = r.preserved_globals;
      jr.codegen_opt_level = r.codegen_opt_level.has_value()
                                 ? static_cast<int8_t>(*r.codegen_opt_level)
                                 : int8_t{-1};
      tier1_indices.push_back(i);
      tier1_reqs.push_back(std::move(jr));
    } else {
      out[i].emplace(compileSwapCandidate(
          r.input, r.new_generation, r.preserved_globals, Tier::Tier0Interp));
    }
  }

  if (!tier1_reqs.empty()) {
    std::vector<jit::SwapCompileTimings> jtimings;
    auto batch_res = jit_->compileModulesForSwapBatch(tier1_reqs, &jtimings, parallel);
    for (size_t k = 0; k < tier1_indices.size(); ++k) {
      const size_t idx = tier1_indices[k];
      auto& res = batch_res[k];
      if (res.ok()) {
        auto& art = res.value();
        if (k < jtimings.size()) {
          art.timings.load_ms = jtimings[k].read_ms + jtimings[k].load_ms;
          art.timings.meta_ms = jtimings[k].meta_ms;
          art.timings.passes_ms = jtimings[k].passes_ms;
          art.timings.codegen_ms = jtimings[k].codegen_ms;
          art.timings.jitlink_ms = jtimings[k].normalize_ms + jtimings[k].jitlink_ms;
          art.timings.lookup_ms = jtimings[k].lookup_ms;
          art.timings.compile_ms = jtimings[k].total_ms;
        }
        std::lock_guard<std::mutex> lk(vm_mu_);
        module_id_to_file_path_[art.module_id] = requests[idx].input.bitcode_path;
        module_id_to_sub_index_[art.module_id] = requests[idx].input.sub_module_index;
      }
      out[idx].emplace(std::move(res));
    }
  }

  for (size_t i = 0; i < requests.size(); ++i) {
    results.push_back(std::move(*out[i]));
  }
  return results;
}

std::string LLVMVM::resolveModuleSourceFile(const index::ModuleDescriptor& desc,
                                            bool* is_overlay_out) const {
  if (is_overlay_out) *is_overlay_out = false;
  std::filesystem::path fp(desc.file_path);
  std::string base_path = (fp.is_absolute() || !manifest_ || manifest_->baseDir().empty())
                              ? desc.file_path
                              : (std::filesystem::path(manifest_->baseDir()) / fp)
                                    .lexically_normal()
                                    .string();
  std::string member_path = base_path;
  if ((desc.flags & index::kModFlagIsArchiveMember) &&
      (desc.flags & index::kModFlagIsThinArchive)) {
    std::filesystem::path mp(desc.member_name);
    if (!mp.is_absolute()) {
      mp = std::filesystem::path(base_path).parent_path() / mp;
    }
    member_path = mp.lexically_normal().string();
  }
  if (!cfg_.obj_overlay_dir.empty() && manifest_ && !manifest_->baseDir().empty()) {
    std::error_code ec;
    auto abs_base = std::filesystem::absolute(std::filesystem::path(manifest_->baseDir()), ec);
    auto abs_mem = std::filesystem::absolute(std::filesystem::path(member_path), ec);
    auto abs_ov = std::filesystem::absolute(std::filesystem::path(cfg_.obj_overlay_dir), ec);
    if (!ec) {
      std::string rel = util::makeRelativeIfUnder(abs_base.lexically_normal().string(),
                                                  abs_mem.lexically_normal().string());
      if (!rel.empty() && rel != "." && rel[0] != '/' && !rel.starts_with("..")) {
        std::string ov_cand =
            (abs_ov.lexically_normal() / rel).lexically_normal().string();
        struct stat st{};
        if (::stat(ov_cand.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
          if (is_overlay_out) *is_overlay_out = true;
          return ov_cand;
        }
      }
    }
  }
  return base_path;
}

Result<void*> LLVMVM::materializeSymbolForTier(std::string_view canonical_name,
                                               Tier target_tier) {
  auto sym_opt = metadata_->getSymbol(canonical_name);
  std::string module_id;
  GenerationId cur_gen = 1;
  if (sym_opt.has_value()) {
    module_id = sym_opt->module_id;
    cur_gen = sym_opt->generation;
  } else if (auto found = manifest_->lookupSymbol(canonical_name)) {
    if (auto desc = manifest_->getModule(found->module_id)) {
      module_id = desc->canonical_id;
    }
  }
  if (module_id.empty()) {
    return Error::make(ErrorCode::NotFound,
                       "symbol '" + std::string(canonical_name) + "' not found for tier switch");
  }

  // Locate bitcode file for the module (either from a prior swap or from the manifest).
  std::string file_path;
  uint32_t sub_idx = 0;
  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    if (auto it = module_id_to_file_path_.find(module_id); it != module_id_to_file_path_.end()) {
      file_path = it->second;
      sub_idx = module_id_to_sub_index_[module_id];
    }
  }
  if (file_path.empty()) {
    if (auto mod_id = manifest_->findModuleByCanonicalId(module_id)) {
      if (auto desc = manifest_->getModule(*mod_id)) {
        file_path = resolveModuleSourceFile(*desc);
        sub_idx = desc->sub_module_index;
      }
    }
  }

  if (target_tier == Tier::Tier0Interp) {
    if (void* existing = interp_->getClosureForFunction(canonical_name)) {
      return existing;
    }
    if (auto mod_id = manifest_->findModuleByCanonicalId(module_id)) {
      if (auto err = materializeModuleTier0(*mod_id); !err) {
        if (void* closure = interp_->getClosureForFunction(canonical_name)) {
          return closure;
        }
      }
    }
    if (file_path.empty()) {
      return Error::make(ErrorCode::NotFound,
                         "no bitcode path available to switch '" +
                             std::string(canonical_name) + "' to Tier 0");
    }
    hotswap::SwapModuleInput in{module_id, file_path, sub_idx};
    auto ext_res = inspectCandidateBitcode(in);
    if (!ext_res.ok()) return ext_res.error();
    auto preserved = metadata_->collectPreservedGlobals(module_id, ext_res.value(), false);
    auto art_res = compileSwapCandidate(in, cur_gen, preserved, Tier::Tier0Interp);
    if (!art_res.ok()) return art_res.error();
    for (const auto& [name, addr, tier] : art_res.value().compiled_functions) {
      if (name == canonical_name) return addr;
    }
    return Error::make(ErrorCode::NotFound,
                       "symbol not present in Tier 0 artifact: " + std::string(canonical_name));
  }

  // target_tier == Tier::Tier1Jit
  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    if (auto it = tier1_body_cache_.find(std::string(canonical_name));
        it != tier1_body_cache_.end() && it->second.first >= cur_gen && it->second.second) {
      return it->second.second;
    }
  }

  // Check if a compiled Tier 1 body for current generation is already linked in JITEngine.
  std::string body_sym = makeVersionedBodyName(canonical_name, cur_gen);
  if (auto body_res = jit_->lookupCanonical(body_sym);
      body_res.ok() && body_res.value() != nullptr) {
    std::lock_guard<std::mutex> lk(vm_mu_);
    tier1_body_cache_[std::string(canonical_name)] = {cur_gen, body_res.value()};
    return body_res.value();
  }

  if (file_path.empty()) {
    return Error::make(ErrorCode::NotFound,
                       "no bitcode path available to compile '" +
                           std::string(canonical_name) + "' to Tier 1");
  }

  hotswap::SwapModuleInput in{module_id, file_path, sub_idx};
  auto ext_res = inspectCandidateBitcode(in);
  if (!ext_res.ok()) return ext_res.error();
  auto preserved = metadata_->collectPreservedGlobals(module_id, ext_res.value(), false);
  // Compile a fresh Tier 1 body generation preserving all live mutable globals.
  const GenerationId tier1_gen = cur_gen + 1;
  auto art_res = jit_->compileModuleForSwap(in, tier1_gen, preserved);
  if (!art_res.ok()) return art_res.error();
  void* found_addr = nullptr;
  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    for (const auto& [name, addr, tier] : art_res.value().compiled_functions) {
      tier1_body_cache_[name] = {tier1_gen, addr};
      if (name == canonical_name) found_addr = addr;
    }
  }
  if (found_addr) return found_addr;
  return Error::make(ErrorCode::NotFound,
                     "symbol not present in Tier 1 artifact: " + std::string(canonical_name));
}

void LLVMVM::reclaimGeneration(hotswap::GenerationResourceHandle handle) {
  if (handle == hotswap::kInvalidResourceHandle) return;
  bool is_tier0 = false;
  {
    std::lock_guard<std::mutex> lk(vm_mu_);
    is_tier0 = tier0_resource_handles_.erase(handle) > 0;
  }
  if (is_tier0) {
    if (interp_) interp_->reclaimModule(handle);
  } else {
    if (jit_) jit_->reclaimResource(handle);
  }
}

void LLVMVM::registerAtForkHooks() {
  static bool registered = false;
  if (!registered) {
    pthread_atfork(&LLVMVM::atForkPrepare, &LLVMVM::atForkParent, &LLVMVM::atForkChild);
    registered = true;
  }
}

// Canonical lock acquisition order to prevent deadlocks across fork():
//   ControlServer -> HotswapManager -> JITEngine -> LLVMVM::vm_mu_
void LLVMVM::atForkPrepare() {
  if (!g_active_vm) return;
  if (g_active_vm->control_) g_active_vm->control_->beforeFork();
  if (g_active_vm->hotswap_) g_active_vm->hotswap_->lockForFork();
  if (g_active_vm->jit_) g_active_vm->jit_->lockForFork();
  g_active_vm->vm_mu_.lock();
  jit::CrashHandler::lockForFork();
}

void LLVMVM::atForkParent() {
  if (!g_active_vm) return;
  jit::CrashHandler::unlockAfterFork();
  g_active_vm->vm_mu_.unlock();
  if (g_active_vm->jit_) g_active_vm->jit_->unlockAfterForkParent();
  if (g_active_vm->hotswap_) g_active_vm->hotswap_->unlockAfterFork();
  if (g_active_vm->control_) g_active_vm->control_->afterForkParent();
}

void LLVMVM::atForkChild() {
  if (!g_active_vm) return;
  jit::CrashHandler::unlockAfterFork();
  g_active_vm->vm_mu_.unlock();
  if (g_active_vm->jit_) g_active_vm->jit_->unlockAfterForkChild();
  if (g_active_vm->hotswap_) g_active_vm->hotswap_->unlockAfterFork();
  if (g_active_vm->control_) g_active_vm->control_->afterForkChild();
}

}  // namespace llvmvm
