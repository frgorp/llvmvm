#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <initializer_list>
#include <string_view>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/core/util.h"
#include "llvmvm/hotswap/control_server.h"
#include "llvmvm/hotswap/json_util.h"

namespace fs = std::filesystem;
using namespace llvmvm;
using namespace llvmvm::hotswap;

namespace {

std::atomic<bool> g_stop_watch{false};
std::atomic<uint64_t> g_tmp_seq{0};

constexpr int kDefaultRpcTimeoutMs = 120000;
constexpr uint64_t kDefaultPchCacheMaxBytes = 4ULL * 1024 * 1024 * 1024;  // 4 GiB

void watchSignalHandler(int) {
  g_stop_watch.store(true, std::memory_order_release);
}

void printUsage() {
  std::cerr
      << "Usage: llvmvm-ctl <command> [options]\n\n"
      << "Commands:\n"
      << "  ps [--session <id>] [--control-dir <dir>] [--json]\n"
      << "      List live llvmvm processes and their role/epoch/swaps.\n\n"
      << "  inspect <pid> [--modules | --symbol <name> | --metadata <mod> | --types [name] | --deps <sym>]\n"
      << "          [--timeout <ms>] [--json]\n"
      << "      Inspect retained metadata, types, symbols, and dependency/inlining graphs.\n\n"
      << "  symbolize <pid> <addr...> [--timeout <ms>] [--json]\n"
      << "      Symbolize one or more JIT slab addresses against a live process's address table.\n\n"
      << "  warmset-preload <pid> [warmset_file...] [--warmset <path> ...] [--reload-manifest]\n"
      << "                  [--timeout <ms>] [--json]\n"
      << "      Incrementally preload one or more warmset files into a live process/zygote.\n"
      << "      With --reload-manifest, asks the process to clear any --exclude-dirty fence and\n"
      << "      safely reload its manifest before preloading (may be run with no warmset paths\n"
      << "      to reload and top up deferred modules).\n\n"
      << "  save-warmset <pid> <path> [--min-modules <N>] [--timeout <ms>] [--json]\n"
      << "      Atomically export the live process's/zygote's current warmset to <path>.\n\n"
      << "  merge-warmsets <out.warmset> <in1.warmset | dir> [...] [--json]\n"
      << "      Deterministically merge and deduplicate LLVMWS01 warmset files (or directories\n"
      << "      containing *.warmset files) into a single canonical warmset file.\n\n"
      << "  swap [--pid <pid> | --role <browser|renderer|gpu|utility|zygote|standalone|all>]\n"
      << "       [--session <id>] [--module <id> ...] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--codegen-opt=<0|1|2>] [--no-parallel] [--timeout <ms>]\n"
      << "       [--allow-state-reset] [--force-breaking] [--json] <file.o|file.bc|file.ll> [...]\n"
      << "      Atomically swap one or more bitcode modules into matching live processes.\n"
      << "      Repeat --module once per input file to pin explicit module IDs.\n\n"
      << "  build-objs [--out-dir <out/LlvmVm>] --target <name> [--target <name2> ...]\n"
      << "       [--reindex [--full-reindex]] [--manifest <path> ...] [--build-cmd <cmd>]\n"
      << "       [--jobs <N> | -j <N>] [--no-order-only] [--no-regen] [--skip-host-generators]\n"
      << "       [--lazy-dirty [--phase1-only] [--input-dirty-list <path>] [--lazy-threshold <N>]\n"
      << "        [--hot-gtest-filter <filter> ...] [--hot-pattern <glob> ...]\n"
      << "        [--warmset <path> ...] [--warmset-dir <dir> ...]]\n"
      << "       [--explain-cmd <cmd>] [--write-dirty-list <path>] [--deps-log <filename>]\n"
      << "       [--overlay-dir <dir>] [--no-shadow-cache] [--dry-run | -n]\n"
      << "       [--keep-ninja-file] [--json]\n"
      << "      Rebuild ONLY the dirty link-step inputs (.o, .a, .rlib, .so, and order-only data deps)\n"
      << "      of one or more executable (`link`) or shared-library (`solink`) Ninja targets in a\n"
      << "      single merged pass, skipping the final LINK steps (useful after header edits). Repeat\n"
      << "      --target (and optionally --manifest 1-to-1) to merge multiple targets into one cached\n"
      << "      wrapper and run incremental `llvmvm-index` in parallel across targets. Before parsing\n"
      << "      link edges, checks `build.ninja`'s generator rule/depfile (unless --no-regen) and\n"
      << "      regenerates `build.ninja` automatically when build files change (e.g. BUILD.gn or\n"
      << "      CMakeLists.txt). With --skip-host-generators, omits executable link edges for any\n"
      << "      other executable that already exists on disk (e.g. snapshot/code-cache generators) via\n"
      << "      a cached shadow Ninja graph under `<out-dir>/.llvmvm_nolink_cache/` (disable caching\n"
      << "      with --no-shadow-cache); safe when editing headers/schemas that do not change the\n"
      << "      generator binary's behavior (run a full build-objs after VM snapshot, IDL, or\n"
      << "      generator-code layout changes). With --lazy-dirty, runs codegen/data outputs eagerly,\n"
      << "      compiles ONLY hot dirty objects (warmset, generated-source, directly-edited, missing,\n"
      << "      or non-thin-archive objects), and records deferred dirty objects in\n"
      << "      `.llvmvm_dirty_objs.tsv` for on-demand VM compilation (cleared on full build-objs).\n"
      << "      When --overlay-dir (or $LLVMVM_OBJ_OVERLAY_DIR) is set, prunes stale overlay .o\n"
      << "      files whose base .o was just rebuilt. Uses $LLVMVM_BUILD_CMD (when --build-cmd is\n"
      << "      omitted), else $NINJA, else `autoninja` if on PATH, else `ninja`, via a `subninja`\n"
      << "      wrapper with chunked phony targets (avoids OS argv length limits on large targets).\n"
      << "      With --build-cmd (or --build-cmd=CMD), {out_dir}, {ninja_file}, and {targets} are\n"
      << "      substituted (otherwise `-f <wrapper> <phony>` is appended with cwd=<out-dir>). With\n"
      << "      --reindex, runs `llvmvm-index --incremental --ninja-dir <out-dir> --target <name>\n"
      << "      -o <manifest>` afterwards (pass --full-reindex to omit --incremental).\n\n"
      << "  compile [--out-dir <out/LlvmVm>] [--in-place | --out-obj-dir <dir> | --overlay-dir <dir>]\n"
      << "       [--local | --ninja | --build-cmd <cmd>] [--jobs <N> | -j <N>]\n"
      << "       [--opt=<0|1|2|3>] [--no-debug | --keep-debug] [--keep-plugins]\n"
      << "       [--keep-split-lto | --no-split-lto] [--keep-sanitizers] [--keep-warnings]\n"
      << "       [--pch | --no-pch | --pch-mode=<auto|on|off|lazy>] [--pch-dir <dir>]\n"
      << "       [--extra-flag <flag>] [--json] <file.cc> [...]\n"
      << "      Recompile one or more TUs concurrently without connecting to a live process (for\n"
      << "      one-shot test binaries or staged swaps). Reuses the Ninja rule cache and canonicalized\n"
      << "      shared auto-preamble PCH cache. Defaults to --overlay-dir $LLVMVM_OBJ_OVERLAY_DIR if\n"
      << "      that environment variable is set, else --in-place (atomic temp+rename over each Ninja\n"
      << "      target .o inside <out-dir>). Both --in-place and --overlay-dir preserve\n"
      << "      -fsplit-lto-unit so multi-submodule (#0/#1) manifests remain valid; pass\n"
      << "      --no-split-lto to strip it, or --out-obj-dir <dir> to emit objects under a separate\n"
      << "      directory (preserving relative object paths).\n\n"
      << "  prewarm-pch [--out-dir <out/LlvmVm>] [--pch-dir <dir>] [--jobs <N> | -j <N>]\n"
      << "       [--for-swap] [--opt=<0|1|2|3>] [--no-debug | --keep-debug] [--keep-plugins]\n"
      << "       [--keep-split-lto | --no-split-lto] [--keep-sanitizers] [--keep-warnings]\n"
      << "       [--extra-flag <flag>] [--json] <file.cc> [...]\n"
      << "      Pre-build canonicalized shared auto-preamble PCHs in parallel ahead of edits.\n"
      << "      Deduplicates identical preambles across files before compiling. Pass --for-swap\n"
      << "      to match `compile-and-swap` defaults (--no-split-lto).\n\n"
      << "  compile-and-swap [--pid <pid> | --role <role|all>] [--session <id>]\n"
      << "       [--out-dir <out/LlvmVm>] [--module <id> ...] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--local | --ninja | --build-cmd <cmd>] [--jobs <N> | -j <N>]\n"
      << "       [--opt=<0|1|2>] [--no-debug | --keep-debug] [--keep-plugins]\n"
      << "       [--no-split-lto | --keep-split-lto] [--keep-sanitizers] [--keep-warnings]\n"
      << "       [--pch | --no-pch | --pch-mode=<auto|on|off|lazy>] [--pch-dir <dir>] [--extra-flag <flag>]\n"
      << "       [--codegen-opt=<0|1|2>] [--no-parallel] [--timeout <ms>]\n"
      << "       [--allow-state-reset] [--force-breaking] [--json] <file.cc> [...]\n"
      << "      Recompile one or more TUs concurrently (preserving C++20 modules) and send all\n"
      << "      resulting objects in ONE atomic multi-module hotswap transaction.\n"
      << "      Build modes:\n"
      << "        --local          Direct fast local compile (default): keeps the project's -O level\n"
      << "                         (e.g. -O2), strips AST plugins, adds -g0 -fno-split-lto-unit\n"
      << "                         -fno-whole-program-vtables -fno-sanitize=array-bounds -w, and uses\n"
      << "                         auto-preamble PCH caching with -fpch-instantiate-templates.\n"
      << "        --ninja          Invoke `autoninja` (if on PATH) or `ninja` on the object target(s)\n"
      << "                         only (no final link) — ideal for remote caches or large batches.\n"
      << "        --build-cmd CMD  Invoke an external/distributed build command in <out-dir>; supports\n"
      << "                         {out_dir} and {targets} placeholders (otherwise appends targets).\n\n"
      << "  rollback [--pid <pid> | --role <role|all>] [--session <id>] [--timeout <ms>] [--json]\n"
      << "           <module_id> [generation]\n"
      << "      O(1) atomic rollback of a module to a previous generation (0 = immediate previous).\n\n"
      << "  tier [--pid <pid> | --role <role|all>] [--session <id>] [--timeout <ms>] [--json]\n"
      << "       <symbol_regex> <0|1>\n"
      << "      Dynamically switch matching live functions between Tier 0 interpreter and Tier 1 JIT.\n\n"
      << "  watch [--pid <pid> | --role <role|all>] [--session <id>] [--out-dir <dir>]\n"
      << "       [--local | --ninja | --build-cmd <cmd>] [--no-pch] [--allow-state-reset]\n"
      << "       [--debounce-ms <N>] [--timeout <ms>] <file_or_dir> [...]\n"
      << "      Watch source/bitcode files via inotify and auto-run compile-and-swap / swap on save.\n";
}

struct TargetFilter {
  std::optional<int32_t> pid;
  std::string role;
  std::string session;
  std::string control_dir;
  bool json_output = false;
  int timeout_ms = kDefaultRpcTimeoutMs;
};

struct SwapRpcOptions {
  bool allow_state_reset = false;
  bool force_breaking = false;
  bool parallel_compile = true;
  std::optional<int> tier_opt;
  std::optional<int> codegen_opt_level;
  int timeout_ms = kDefaultRpcTimeoutMs;
};

enum class BuildMode {
  Local = 0,
  Ninja = 1,
  CustomCmd = 2,
};

enum class PchMode {
  Auto = 0,
  On = 1,
  Off = 2,
  Lazy = 3,
};

bool parsePchModeValue(std::string_view v, PchMode& out) {
  if (v == "auto") {
    out = PchMode::Auto;
    return true;
  }
  if (v == "on") {
    out = PchMode::On;
    return true;
  }
  if (v == "off") {
    out = PchMode::Off;
    return true;
  }
  if (v == "lazy") {
    out = PchMode::Lazy;
    return true;
  }
  return false;
}

struct FastCompileOptions {
  BuildMode mode = BuildMode::Local;
  std::string build_cmd;
  size_t jobs = 0;  // 0 = auto (min(N, hw_concurrency))
  std::optional<int> opt_level;  // nullopt = preserve project's -O flag (e.g. -O2)
  bool strip_debug = true;
  bool strip_plugins = true;
  bool strip_split_lto = true;
  bool strip_sanitizers = true;
  bool suppress_warnings = true;
  bool use_pch = true;
  PchMode pch_mode = PchMode::Auto;
  bool pch_mode_explicit = false;
  std::string pch_dir;  // empty = default ~/.cache/llvmvm/pch
  std::vector<std::string> extra_flags;
};

void applyPchModeFromEnv(FastCompileOptions& opts) {
  if (opts.pch_mode_explicit) return;
  if (const char* env = std::getenv("LLVMVM_PCH_MODE"); env && *env) {
    PchMode m = PchMode::Auto;
    if (parsePchModeValue(env, m)) {
      opts.pch_mode = m;
      opts.use_pch = (m != PchMode::Off);
    }
  }
}

std::string buildRpcRequest(int id, const std::string& method, const json::Value& params) {
  json::Value req = json::Value::object();
  req["jsonrpc"] = "2.0";
  req["id"] = id;
  req["method"] = method;
  req["params"] = params;
  return json::dump(req);
}

bool parseIntOpt(const std::string& s, int& out) {
  try {
    size_t idx = 0;
    int v = std::stoi(s, &idx);
    if (idx != s.size()) return false;
    out = v;
    return true;
  } catch (...) {
    return false;
  }
}

bool parseKeyValIntFlag(const std::vector<std::string>& args,
                        size_t& i,
                        std::string_view prefix,
                        int& out) {
  const std::string& a = args[i];
  if (a == prefix && i + 1 < args.size()) {
    return parseIntOpt(args[++i], out);
  }
  if (a.size() > prefix.size() + 1 && a.starts_with(prefix) && a[prefix.size()] == '=') {
    return parseIntOpt(a.substr(prefix.size() + 1), out);
  }
  return false;
}

void refreshProcessStatus(ProcessDescriptor& pd, int timeout_ms = 1000) {
  auto resp = ControlClient::sendRequest(
      pd.socket_path, buildRpcRequest(1, "status", json::Value::object()), timeout_ms);
  if (!resp.ok()) return;
  auto parsed = json::parse(resp.value());
  if (!parsed.ok() || !parsed.value().isObject()) return;
  const auto* res = parsed.value().get("result");
  if (!res || !res->isObject()) return;
  if (const auto* v = res->get("role"); v && v->isString()) {
    const auto& r = v->asString();
    if (r == "browser") pd.role = ProcessRole::Browser;
    else if (r == "renderer") pd.role = ProcessRole::Renderer;
    else if (r == "gpu") pd.role = ProcessRole::Gpu;
    else if (r == "utility") pd.role = ProcessRole::Utility;
    else if (r == "zygote") pd.role = ProcessRole::Zygote;
    else pd.role = ProcessRole::Standalone;
  }
  if (const auto* v = res->get("epoch")) pd.epoch = v->asUint();
  if (const auto* v = res->get("swaps")) pd.swaps = v->asUint();
  if (const auto* v = res->get("loaded_modules")) pd.loaded_modules = v->asUint();
  if (const auto* v = res->get("cmdline"); v && v->isString()) pd.cmdline = v->asString();
}

std::vector<ProcessDescriptor> resolveTargets(const TargetFilter& filter) {
  std::string effective_session = filter.session;
  if (effective_session.empty()) {
    if (const char* env_sess = std::getenv("LLVMVM_SESSION"); env_sess && *env_sess) {
      effective_session = env_sess;
    }
  }
  auto all = ControlClient::listProcesses(filter.control_dir, effective_session);
  // If targeting a specific PID and it wasn't found under LLVMVM_SESSION, fall back to all sessions.
  if (filter.pid.has_value() && !effective_session.empty()) {
    bool found_pid = false;
    for (const auto& pd : all) {
      if (pd.pid == *filter.pid) {
        found_pid = true;
        break;
      }
    }
    if (!found_pid) {
      all = ControlClient::listProcesses(filter.control_dir, "");
    }
  }
  std::vector<ProcessDescriptor> matched;
  for (auto& pd : all) {
    refreshProcessStatus(pd, 500);
    if (filter.pid.has_value()) {
      if (pd.pid == *filter.pid) matched.push_back(std::move(pd));
      continue;
    }
    if (!filter.role.empty() && filter.role != "all") {
      std::string role_str(processRoleToString(pd.role));
      if (role_str == filter.role ||
          (filter.role == "gpu-process" && pd.role == ProcessRole::Gpu)) {
        matched.push_back(std::move(pd));
      }
      continue;
    }
    matched.push_back(std::move(pd));
  }
  return matched;
}

std::string shellQuote(std::string_view s) {
  std::string out = "'";
  for (char c : s) {
    if (c == '\'') out.append("'\\''");
    else out.push_back(c);
  }
  out.push_back('\'');
  return out;
}

// Splits a shell command line into tokens, preserving quotes and backslash escapes.
std::vector<std::string> splitShellTokens(std::string_view cmd) {
  std::vector<std::string> toks;
  std::string cur;
  char quote_ch = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (quote_ch) {
      cur.push_back(c);
      if (c == quote_ch) {
        quote_ch = 0;
      } else if (c == '\\' && quote_ch == '"' && i + 1 < cmd.size()) {
        cur.push_back(cmd[++i]);
      }
    } else if (c == '\\' && i + 1 < cmd.size()) {
      cur.push_back(c);
      cur.push_back(cmd[++i]);
    } else if (c == '\'' || c == '"') {
      quote_ch = c;
      cur.push_back(c);
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) toks.push_back(std::move(cur));
  return toks;
}

std::string unquoteShellToken(std::string_view tok) {
  std::string out;
  out.reserve(tok.size());
  char quote_ch = 0;
  for (size_t i = 0; i < tok.size(); ++i) {
    char c = tok[i];
    if (quote_ch) {
      if (c == quote_ch) {
        quote_ch = 0;
      } else if (c == '\\' && quote_ch == '"' && i + 1 < tok.size()) {
        char n = tok[++i];
        if (n == '"' || n == '\\' || n == '$' || n == '`') out.push_back(n);
        else {
          out.push_back('\\');
          out.push_back(n);
        }
      } else {
        out.push_back(c);
      }
    } else if (c == '\\' && i + 1 < tok.size()) {
      out.push_back(tok[++i]);
    } else if (c == '\'' || c == '"') {
      quote_ch = c;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string joinShellTokens(const std::vector<std::string>& toks) {
  std::string out;
  size_t total = toks.size();
  for (const auto& t : toks) total += t.size();
  out.reserve(total);
  for (size_t i = 0; i < toks.size(); ++i) {
    if (i > 0) out.push_back(' ');
    out.append(toks[i]);
  }
  return out;
}

std::string replaceAll(std::string_view s, std::string_view from, std::string_view to) {
  if (from.empty()) return std::string(s);
  std::string out;
  out.reserve(s.size());
  size_t pos = 0;
  while (pos < s.size()) {
    size_t found = s.find(from, pos);
    if (found == std::string_view::npos) {
      out.append(s.substr(pos));
      break;
    }
    out.append(s.substr(pos, found - pos));
    out.append(to);
    pos = found + from.size();
  }
  return out;
}

std::string escapeCppString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 4);
  for (char c : s) {
    if (c == '\\' || c == '"') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

std::optional<std::string> findExecutableOnPath(std::string_view name) {
  const char* path_env = std::getenv("PATH");
  if (!path_env || !*path_env) return std::nullopt;
  std::string_view pv(path_env);
  size_t pos = 0;
  while (pos <= pv.size()) {
    size_t colon = pv.find(':', pos);
    std::string_view dir = (colon == std::string_view::npos) ? pv.substr(pos)
                                                             : pv.substr(pos, colon - pos);
    if (!dir.empty()) {
      fs::path cand = fs::path(dir) / name;
      if (access(cand.c_str(), X_OK) == 0) {
        return cand.string();
      }
    }
    if (colon == std::string_view::npos) break;
    pos = colon + 1;
  }
  return std::nullopt;
}

bool readFileToString(const fs::path& p, std::string& out) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  in.seekg(0, std::ios::end);
  std::streamoff sz = in.tellg();
  if (sz > 0) out.resize(static_cast<size_t>(sz));
  in.seekg(0, std::ios::beg);
  if (sz > 0) {
    in.read(out.data(), sz);
    return in.good() || in.eof();
  }
  out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return true;
}

bool writeStringToFile(const fs::path& p, std::string_view data) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out.write(data.data(), static_cast<std::streamsize>(data.size()));
  return out.good();
}

// ===========================================================================
// Ninja & compile_commands.json Command Extraction (Shared Rule Cache)
// ===========================================================================

struct NinjaCompileSpec {
  std::string work_dir;      // e.g. /path/to/out/LlvmVm
  std::string orig_out_obj;  // e.g. obj/base/base/dispatcher.o
  std::string input_src;     // e.g. ../../base/allocator/dispatcher/dispatcher.cc
  std::string command;       // Fully expanded compile command (with ${module_deps_no_self}!)
};

std::string trim(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
  size_t e = sv.size();
  while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n'))
    --e;
  return std::string(sv.substr(b, e - b));
}

bool readNinjaLogicalLines(const fs::path& file_path, std::vector<std::string>& lines_out) {
  std::ifstream in(file_path);
  if (!in) return false;
  std::string raw;
  std::string cur;
  bool continuing = false;
  while (std::getline(in, raw)) {
    if (!raw.empty() && raw.back() == '\r') raw.pop_back();
    if (continuing) {
      size_t first = 0;
      while (first < raw.size() && (raw[first] == ' ' || raw[first] == '\t')) ++first;
      cur.append(raw.substr(first));
    } else {
      cur = raw;
    }
    size_t trailing_dollars = 0;
    for (size_t i = cur.size(); i > 0 && cur[i - 1] == '$'; --i) ++trailing_dollars;
    if ((trailing_dollars % 2) == 1) {
      cur.pop_back();
      continuing = true;
    } else {
      lines_out.push_back(std::move(cur));
      cur.clear();
      continuing = false;
    }
  }
  if (!cur.empty()) lines_out.push_back(std::move(cur));
  return true;
}

std::string expandNinjaExpr(
    std::string_view expr,
    const std::unordered_map<std::string, std::string>& edge_vars,
    const std::unordered_map<std::string, std::string>& file_vars,
    const std::unordered_map<std::string, std::string>& global_vars) {
  auto lookup = [&](std::string_view name) -> std::string_view {
    std::string key(name);
    if (auto it = edge_vars.find(key); it != edge_vars.end()) return it->second;
    if (auto it = file_vars.find(key); it != file_vars.end()) return it->second;
    if (auto it = global_vars.find(key); it != global_vars.end()) return it->second;
    return "";
  };

  std::string out;
  out.reserve(expr.size() * 2);
  for (size_t i = 0; i < expr.size();) {
    if (expr[i] != '$') {
      out.push_back(expr[i++]);
      continue;
    }
    if (i + 1 >= expr.size()) {
      out.push_back(expr[i++]);
      break;
    }
    char next = expr[i + 1];
    if (next == '$' || next == ' ' || next == ':') {
      out.push_back(next);
      i += 2;
    } else if (next == '{') {
      size_t close = expr.find('}', i + 2);
      if (close == std::string_view::npos) {
        out.push_back(expr[i++]);
      } else {
        out.append(lookup(expr.substr(i + 2, close - (i + 2))));
        i = close + 1;
      }
    } else if (std::isalnum(static_cast<unsigned char>(next)) || next == '_' || next == '-') {
      size_t j = i + 1;
      while (j < expr.size() &&
             (std::isalnum(static_cast<unsigned char>(expr[j])) ||
              expr[j] == '_' || expr[j] == '-')) {
        ++j;
      }
      out.append(lookup(expr.substr(i + 1, j - (i + 1))));
      i = j;
    } else {
      out.push_back(expr[i++]);
    }
  }
  return out;
}

std::string unescapeNinjaToken(std::string_view tok) {
  std::string out;
  out.reserve(tok.size());
  for (size_t i = 0; i < tok.size(); ++i) {
    if (tok[i] == '$' && i + 1 < tok.size() &&
        (tok[i + 1] == ' ' || tok[i + 1] == ':' || tok[i + 1] == '$')) {
      out.push_back(tok[++i]);
    } else {
      out.push_back(tok[i]);
    }
  }
  return out;
}

void parseRulesFromNinja(const fs::path& ninja_file,
                         std::unordered_map<std::string, std::string>& rule_cmds,
                         std::unordered_map<std::string, std::string>& global_vars) {
  std::vector<std::string> lines;
  if (!readNinjaLogicalLines(ninja_file, lines)) return;
  std::string cur_rule;
  for (const auto& line : lines) {
    if (line.empty() || line[0] == '#') continue;
    if (line.starts_with("rule ")) {
      cur_rule = trim(std::string_view(line).substr(5));
      continue;
    }
    if ((line[0] == ' ' || line[0] == '\t') && !cur_rule.empty()) {
      std::string t = trim(line);
      if (t.starts_with("command")) {
        auto eq = t.find('=');
        if (eq != std::string::npos) {
          rule_cmds[cur_rule] = trim(std::string_view(t).substr(eq + 1));
        }
      }
      continue;
    }
    cur_rule.clear();
    if (!line.starts_with("build ") && !line.starts_with("subninja ") &&
        !line.starts_with("include ") && !line.starts_with("pool ") &&
        !line.starts_with("default ")) {
      auto eq = line.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(line).substr(0, eq));
        std::string v = trim(std::string_view(line).substr(eq + 1));
        if (!k.empty()) global_vars[k] = v;
      }
    }
  }
}

bool fileContainsSubstring(const fs::path& p, std::string_view needle1, std::string_view needle2) {
  std::string buf;
  if (!readFileToString(p, buf)) return false;
  if (buf.find(needle1) != std::string::npos) return true;
  if (!needle2.empty() && buf.find(needle2) != std::string::npos) return true;
  return false;
}

std::optional<NinjaCompileSpec> extractFromSubninja(
    const fs::path& subninja_path,
    const fs::path& out_dir,
    const std::string& rel_from_out,
    const std::string& rel_from_repo,
    const std::string& temp_out_obj,
    const std::unordered_map<std::string, std::string>& rule_cmds,
    const std::unordered_map<std::string, std::string>& global_vars) {
  if (!fileContainsSubstring(subninja_path, rel_from_out, rel_from_repo)) {
    return std::nullopt;
  }

  std::vector<std::string> lines;
  if (!readNinjaLogicalLines(subninja_path, lines)) return std::nullopt;

  std::unordered_map<std::string, std::string> file_vars;

  for (size_t i = 0; i < lines.size(); ++i) {
    const std::string& line = lines[i];
    if (line.empty() || line[0] == '#') continue;

    if (!line.starts_with("build ") && line[0] != ' ' && line[0] != '\t' &&
        !line.starts_with("rule ") && !line.starts_with("subninja ") &&
        !line.starts_with("include ") && !line.starts_with("pool ") &&
        !line.starts_with("default ")) {
      auto eq = line.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(line).substr(0, eq));
        std::string v = trim(std::string_view(line).substr(eq + 1));
        file_vars[k] = v;
      }
      continue;
    }

    if (!line.starts_with("build ")) continue;

    size_t colon = std::string::npos;
    for (size_t pos = 6; pos < line.size(); ++pos) {
      if (line[pos] == ':' && (pos == 0 || line[pos - 1] != '$')) {
        colon = pos;
        break;
      }
    }
    if (colon == std::string::npos) continue;

    std::string out_part = trim(std::string_view(line).substr(6, colon - 6));
    std::string rhs = trim(std::string_view(line).substr(colon + 1));
    size_t pipe = rhs.find(" | ");
    if (pipe != std::string::npos) rhs = rhs.substr(0, pipe);
    size_t dpipe = rhs.find(" || ");
    if (dpipe != std::string::npos) rhs = rhs.substr(0, dpipe);

    std::istringstream iss(rhs);
    std::string rule_name;
    std::string first_in;
    iss >> rule_name >> first_in;
    if (rule_name.empty() || first_in.empty()) continue;

    if (rule_name == "phony" || rule_name == "link" || rule_name == "alink" ||
        rule_name == "solink" || rule_name == "stamp") {
      continue;
    }
    auto rule_it = rule_cmds.find(rule_name);
    if (rule_it == rule_cmds.end()) continue;

    std::string unescaped_in = unescapeNinjaToken(first_in);
    std::string norm_in = fs::path(unescaped_in).lexically_normal().string();
    const bool matches =
        (unescaped_in == rel_from_out) || (norm_in == rel_from_out) ||
        (!rel_from_repo.empty() &&
         (unescaped_in == rel_from_repo ||
          (unescaped_in.size() > rel_from_repo.size() &&
           unescaped_in.ends_with(rel_from_repo) &&
           unescaped_in[unescaped_in.size() - rel_from_repo.size() - 1] == '/')));
    if (!matches) continue;

    std::unordered_map<std::string, std::string> edge_vars;
    for (size_t j = i + 1; j < lines.size(); ++j) {
      if (lines[j].empty()) continue;
      if (lines[j][0] != ' ' && lines[j][0] != '\t') break;
      auto eq = lines[j].find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(lines[j]).substr(0, eq));
        std::string v = trim(std::string_view(lines[j]).substr(eq + 1));
        edge_vars[k] = v;
      }
    }

    // Bind ${in} to original source and ${out} to temp_out_obj so neither -o nor -MF
    // overwrites live mmap'd objects inside out_dir.
    edge_vars["in"] = unescaped_in;
    edge_vars["out"] = temp_out_obj;

    std::string cmd = expandNinjaExpr(rule_it->second, edge_vars, file_vars, global_vars);
    if (cmd.find('$') != std::string::npos) {
      cmd = expandNinjaExpr(cmd, edge_vars, file_vars, global_vars);
    }

    // Use the first explicit output before any space (Ninja allows multiple outputs).
    std::string primary_out = unescapeNinjaToken(out_part);
    if (size_t sp = primary_out.find(' '); sp != std::string::npos) {
      // Only split on unescaped space from out_part.
      std::string first_out_tok;
      for (size_t k = 0; k < out_part.size(); ++k) {
        if (out_part[k] == '$' && k + 1 < out_part.size()) {
          first_out_tok.push_back(out_part[k]);
          first_out_tok.push_back(out_part[++k]);
        } else if (out_part[k] == ' ') {
          break;
        } else {
          first_out_tok.push_back(out_part[k]);
        }
      }
      primary_out = unescapeNinjaToken(first_out_tok);
    }

    NinjaCompileSpec spec;
    spec.work_dir = out_dir.string();
    spec.orig_out_obj = std::move(primary_out);
    spec.input_src = std::move(unescaped_in);
    spec.command = std::move(cmd);
    return spec;
  }

  return std::nullopt;
}

std::string rewriteOutputInCommand(const std::string& cmd,
                                   const std::string& temp_out_obj,
                                   std::string* out_orig_obj) {
  auto toks = splitShellTokens(cmd);
  bool replaced_o = false;
  for (size_t i = 0; i < toks.size(); ++i) {
    if (toks[i] == "-o" && i + 1 < toks.size()) {
      if (out_orig_obj) *out_orig_obj = unquoteShellToken(toks[i + 1]);
      toks[i + 1] = shellQuote(temp_out_obj);
      replaced_o = true;
      ++i;
    } else if (toks[i] == "-MF" && i + 1 < toks.size()) {
      toks[i + 1] = shellQuote(temp_out_obj + ".d");
      ++i;
    }
  }
  if (!replaced_o) {
    toks.push_back("-o");
    toks.push_back(shellQuote(temp_out_obj));
  }
  return joinShellTokens(toks);
}

// Parses toolchain.ninja / build.ninja (or compile_commands.json) once across a multi-file batch.
struct NinjaRuleCache {
  struct CompDbEntry {
    std::string work_dir;
    std::string raw_cmd;
    std::string input_src;
    std::string output;
  };

  fs::path abs_out;
  bool initialized = false;
  bool has_build_ninja = false;
  bool subninjas_loaded = false;
  std::unordered_map<std::string, CompDbEntry> compdb_by_file;
  std::unordered_map<std::string, std::string> rule_cmds;
  std::unordered_map<std::string, std::string> global_vars;
  std::vector<fs::path> subninjas;

  Error init(const fs::path& out_dir) {
    if (initialized) return Error::success();
    std::error_code ec;
    abs_out = fs::weakly_canonical(out_dir, ec);
    if (ec) abs_out = fs::absolute(out_dir, ec);

    fs::path compdb = abs_out / "compile_commands.json";
    if (fs::exists(compdb, ec)) {
      std::string content;
      if (readFileToString(compdb, content)) {
        auto parsed = json::parse(content);
        if (parsed.ok() && parsed.value().isArray()) {
          for (const auto& entry : parsed.value().asArray()) {
            if (!entry.isObject()) continue;
            const auto* file_v = entry.get("file");
            const auto* dir_v = entry.get("directory");
            if (!file_v || !file_v->isString() || !dir_v || !dir_v->isString()) continue;
            fs::path entry_file(file_v->asString());
            if (entry_file.is_relative()) entry_file = fs::path(dir_v->asString()) / entry_file;
            std::error_code e2;
            fs::path norm_entry = fs::weakly_canonical(entry_file, e2);
            if (e2) norm_entry = entry_file.lexically_normal();

            std::string raw_cmd;
            if (const auto* cmd_v = entry.get("command"); cmd_v && cmd_v->isString()) {
              raw_cmd = cmd_v->asString();
            } else if (const auto* args_v = entry.get("arguments"); args_v && args_v->isArray()) {
              for (size_t i = 0; i < args_v->asArray().size(); ++i) {
                if (i > 0) raw_cmd.push_back(' ');
                raw_cmd.append(shellQuote(args_v->asArray()[i].asString()));
              }
            }
            if (!raw_cmd.empty()) {
              CompDbEntry ce;
              ce.work_dir = dir_v->asString();
              ce.raw_cmd = std::move(raw_cmd);
              ce.input_src = file_v->asString();
              if (const auto* out_v = entry.get("output"); out_v && out_v->isString()) {
                ce.output = out_v->asString();
              }
              compdb_by_file.emplace(norm_entry.string(), ce);
              compdb_by_file.emplace(entry_file.lexically_normal().string(), std::move(ce));
            }
          }
        }
      }
    }

    fs::path build_ninja = abs_out / "build.ninja";
    if (fs::exists(build_ninja, ec)) {
      has_build_ninja = true;
      fs::path toolchain_ninja = abs_out / "toolchain.ninja";
      if (fs::exists(toolchain_ninja, ec)) {
        parseRulesFromNinja(toolchain_ninja, rule_cmds, global_vars);
      }
      parseRulesFromNinja(build_ninja, rule_cmds, global_vars);
    }

    if (!has_build_ninja && compdb_by_file.empty()) {
      return Error::make(ErrorCode::NotFound,
                         "neither compile_commands.json nor build.ninja found in '" +
                             abs_out.string() + "'");
    }
    initialized = true;
    return Error::success();
  }

  void ensureSubninjasLoaded() {
    if (subninjas_loaded || !has_build_ninja) return;
    subninjas_loaded = true;
    std::error_code ec;
    auto collect = [&](const fs::path& nf) {
      std::ifstream in(nf);
      std::string line;
      while (std::getline(in, line)) {
        if (line.starts_with("subninja ")) {
          std::string sub = trim(std::string_view(line).substr(9));
          if (!sub.empty() && sub != "toolchain.ninja") {
            subninjas.push_back(abs_out / sub);
          }
        }
      }
    };
    collect(abs_out / "build.ninja");
    fs::path tc = abs_out / "toolchain.ninja";
    if (fs::exists(tc, ec)) collect(tc);
  }
};

Result<NinjaCompileSpec> findCompileCommand(NinjaRuleCache& cache,
                                            const fs::path& source_file,
                                            const std::string& temp_out_obj) {
  std::error_code ec;
  fs::path abs_src = fs::weakly_canonical(source_file, ec);
  if (ec) abs_src = fs::absolute(source_file, ec);

  // 1. Check cached compile_commands.json map.
  if (!cache.compdb_by_file.empty()) {
    auto it = cache.compdb_by_file.find(abs_src.string());
    if (it == cache.compdb_by_file.end()) {
      it = cache.compdb_by_file.find(fs::absolute(source_file, ec).lexically_normal().string());
    }
    if (it != cache.compdb_by_file.end()) {
      NinjaCompileSpec spec;
      spec.work_dir = it->second.work_dir;
      spec.input_src = it->second.input_src;
      spec.orig_out_obj = it->second.output;
      std::string parsed_orig;
      spec.command = rewriteOutputInCommand(it->second.raw_cmd, temp_out_obj, &parsed_orig);
      if (spec.orig_out_obj.empty()) spec.orig_out_obj = std::move(parsed_orig);
      return spec;
    }
  }

  if (!cache.has_build_ninja) {
    return Error::make(ErrorCode::NotFound,
                       "could not locate compile entry for '" + source_file.string() +
                           "' in '" + cache.abs_out.string() + "'");
  }

  const fs::path& abs_out = cache.abs_out;
  fs::path build_ninja = abs_out / "build.ninja";

  std::string rel_from_out = fs::relative(abs_src, abs_out, ec).lexically_normal().string();
  if (ec || rel_from_out.empty()) rel_from_out = source_file.string();

  std::string rel_from_repo = rel_from_out;
  while (rel_from_repo.starts_with("../")) rel_from_repo.erase(0, 3);
  while (rel_from_repo.starts_with("./")) rel_from_repo.erase(0, 2);

  // 2a. Direct build.ninja check (small / single-file Ninja projects).
  if (auto spec = extractFromSubninja(build_ninja, abs_out, rel_from_out, rel_from_repo,
                                      temp_out_obj, cache.rule_cmds, cache.global_vars)) {
    return *spec;
  }

  // 2b. Fast-path for GN/Chromium: walk obj/<parent_dir>/*.ninja up to obj/ (~1-5ms).
  std::set<fs::path> checked;
  fs::path dir_cursor = fs::path(rel_from_repo).parent_path();
  while (true) {
    fs::path obj_dir = dir_cursor.empty() ? (abs_out / "obj") : (abs_out / "obj" / dir_cursor);
    if (fs::exists(obj_dir, ec) && fs::is_directory(obj_dir, ec)) {
      for (const auto& ent : fs::directory_iterator(obj_dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        if (ent.path().extension() != ".ninja") continue;
        if (!checked.insert(ent.path()).second) continue;
        if (auto spec = extractFromSubninja(ent.path(), abs_out, rel_from_out, rel_from_repo,
                                            temp_out_obj, cache.rule_cmds, cache.global_vars)) {
          return *spec;
        }
      }
    }
    if (dir_cursor.empty() || dir_cursor == dir_cursor.parent_path()) break;
    dir_cursor = dir_cursor.parent_path();
  }

  // 2c. Full fallback: scan all subninjas referenced by build.ninja / toolchain.ninja.
  cache.ensureSubninjasLoaded();
  for (const auto& sub : cache.subninjas) {
    if (!checked.insert(sub).second) continue;
    if (auto spec = extractFromSubninja(sub, abs_out, rel_from_out, rel_from_repo,
                                        temp_out_obj, cache.rule_cmds, cache.global_vars)) {
      return *spec;
    }
  }

  return Error::make(ErrorCode::NotFound,
                     "could not locate Ninja build rule for '" + source_file.string() +
                         "' in '" + abs_out.string() + "'");
}

// ===========================================================================
// Fast-Local Flag Rewriting & Auto-Preamble PCH Caching
// ===========================================================================

bool flagTakesSeparateArg(std::string_view u) {
  static const std::unordered_set<std::string_view> kTwoArgFlags = {
      "-o", "-MF", "-MT", "-MQ", "-MJ", "-D", "-U", "-I", "-isystem", "-iquote",
      "-idirafter", "-iprefix", "-iwithprefix", "-iwithprefixbefore", "-isysroot",
      "--sysroot", "-include", "-imacros", "-include-pch", "-x", "-target",
      "-Xclang", "-mllvm", "-Xpreprocessor", "-Xassembler", "-resource-dir",
      "-gcc-toolchain", "-L", "-l", "-b", "-V", "-param", "--param",
  };
  return kTwoArgFlags.contains(u);
}

bool isDebugFlag(std::string_view u) {
  return u == "-g" || u == "-g0" || u == "-g1" || u == "-g2" || u == "-g3" ||
         u == "-gline-tables-only" || u == "-gsplit-dwarf" || u == "-gno-split-dwarf" ||
         u == "-gsimple-template-names" || u == "-gno-simple-template-names" ||
         u == "-gcolumn-info" || u == "-gno-column-info" || u == "-gdwarf" ||
         u == "-gdwarf-aranges" || u == "-gno-dwarf-aranges" ||
         u == "-fdebug-info-for-profiling" || u == "-gembed-source" ||
         u.starts_with("-gdwarf-") || u.starts_with("-ggdb") ||
         u.starts_with("-gsplit-dwarf=");
}

bool isOptFlag(std::string_view u) {
  return u == "-O" || u == "-O0" || u == "-O1" || u == "-O2" || u == "-O3" ||
         u == "-Os" || u == "-Oz" || u == "-Og" || u == "-Ofast";
}

bool isClangBinary(std::string_view unquoted_exe) {
  std::string base = fs::path(unquoted_exe).filename().string();
  return base == "clang" || base == "clang++" ||
         base.starts_with("clang-") || base.starts_with("clang++-");
}

struct ParsedCompileCmd {
  std::string compiler_tok;
  std::string compiler_unquoted;
  std::string input_tok;
  std::vector<std::string> base_flags;   // Fast-local flags without -c, -o, -MF/-MMD/-MD, input
  std::vector<std::string> pcm_files;    // Extracted from -fmodule-file=... for PCH freshness check
  bool saw_dash_c = false;
  bool pch_eligible = true;
};

ParsedCompileCmd buildFastLocalCommand(const NinjaCompileSpec& spec,
                                       const fs::path& source_file,
                                       const FastCompileOptions& opts) {
  ParsedCompileCmd parsed;
  auto toks = splitShellTokens(spec.command);
  if (toks.empty()) {
    parsed.pch_eligible = false;
    return parsed;
  }

  parsed.compiler_tok = toks[0];
  parsed.compiler_unquoted = unquoteShellToken(toks[0]);
  if (!isClangBinary(parsed.compiler_unquoted)) {
    parsed.pch_eligible = false;
  }

  const std::string src_fname = source_file.filename().string();
  const std::string norm_spec_in = fs::path(spec.input_src).lexically_normal().string();
  bool has_lto = false;
  bool has_array_bounds_san = false;

  for (size_t i = 1; i < toks.size();) {
    const std::string u = unquoteShellToken(toks[i]);

    // Strip output / depfile flags (we emit our own -o and optional PCH -MMD -MF).
    if (u == "-c") {
      parsed.saw_dash_c = true;
      ++i;
      continue;
    }
    if (u == "-o" || u == "-MF" || u == "-MT" || u == "-MQ" || u == "-MJ") {
      i += (i + 1 < toks.size()) ? 2 : 1;
      continue;
    }
    if (u.starts_with("-o") && u.size() > 2 && u[2] != '-') {
      ++i;
      continue;
    }
    if (u == "-MMD" || u == "-MD") {
      ++i;
      continue;
    }

    // Track flags incompatible with auto-preamble PCH (we still run fast direct compile).
    if (u == "-E" || u == "-S" || u == "-emit-pch") {
      parsed.pch_eligible = false;
    }
    if (u == "-x" || u == "-include-pch" || u == "-include" || u == "-imacros") {
      parsed.pch_eligible = false;
    }

    // Strip Clang AST plugins (-Xclang -add-plugin / -plugin / -load / -plugin-arg-*).
    if (u == "-Xclang" && i + 1 < toks.size()) {
      const std::string u1 = unquoteShellToken(toks[i + 1]);
      if (opts.strip_plugins &&
          (u1 == "-add-plugin" || u1 == "-plugin" || u1 == "-load" ||
           u1.starts_with("-plugin-arg-"))) {
        if (i + 3 < toks.size() && unquoteShellToken(toks[i + 2]) == "-Xclang") {
          i += 4;
        } else {
          i += 2;
        }
        continue;
      }
      if (opts.strip_debug &&
          (u1.starts_with("-debug-info-kind=") || u1.starts_with("-dwarf-version=") ||
           u1 == "-fuse-ctor-homing")) {
        i += 2;
        continue;
      }
      if (u1 == "-emit-pch") {
        parsed.pch_eligible = false;
      }
      parsed.base_flags.push_back(toks[i]);
      parsed.base_flags.push_back(toks[i + 1]);
      i += 2;
      continue;
    }
    if (opts.strip_plugins &&
        (u.starts_with("-fplugin=") || u.starts_with("-fplugin-arg-"))) {
      ++i;
      continue;
    }

    // Strip debug flags when -g0 is enabled.
    if (opts.strip_debug && isDebugFlag(u)) {
      ++i;
      continue;
    }

    // Track LTO and strip split-LTO / whole-program-vtables flags.
    if (u == "-flto" || u.starts_with("-flto=")) {
      has_lto = true;
    }
    if (opts.strip_split_lto &&
        (u == "-fsplit-lto-unit" || u == "-fno-split-lto-unit" ||
         u == "-fwhole-program-vtables" || u == "-fno-whole-program-vtables")) {
      has_lto = true;
      ++i;
      continue;
    }

    if (u == "-fsanitize=array-bounds") {
      has_array_bounds_san = true;
    }

    // Replace existing -O* flag only when --opt=<N> was explicitly requested.
    if (opts.opt_level.has_value() && isOptFlag(u)) {
      ++i;
      continue;
    }

    // Track C++20 module .pcm inputs (always preserved; also checked for PCH freshness).
    if (u.starts_with("-fmodule-file=")) {
      std::string_view rest = std::string_view(u).substr(14);
      if (size_t eq = rest.find('='); eq != std::string_view::npos) {
        rest = rest.substr(eq + 1);
      }
      if (!rest.empty()) parsed.pcm_files.emplace_back(rest);
      parsed.base_flags.push_back(toks[i]);
      ++i;
      continue;
    }

    // Keep two-token flags paired so their argument is never mistaken for the input file.
    if (flagTakesSeparateArg(u)) {
      parsed.base_flags.push_back(toks[i]);
      if (i + 1 < toks.size()) {
        parsed.base_flags.push_back(toks[i + 1]);
        i += 2;
      } else {
        ++i;
      }
      continue;
    }

    // Identify the positional input source file.
    if (!u.empty() && u[0] != '-' && u[0] != '@') {
      const std::string norm_u = fs::path(u).lexically_normal().string();
      if (parsed.input_tok.empty() &&
          (u == spec.input_src || norm_u == norm_spec_in ||
           fs::path(u).filename().string() == src_fname)) {
        parsed.input_tok = toks[i];
        ++i;
        continue;
      }
    }

    parsed.base_flags.push_back(toks[i]);
    ++i;
  }

  if (parsed.input_tok.empty()) {
    parsed.input_tok = shellQuote(spec.input_src);
  }
  if (!parsed.saw_dash_c) {
    parsed.pch_eligible = false;
  }

  // Append fast-local overrides.
  if (opts.opt_level.has_value()) {
    parsed.base_flags.push_back("-O" + std::to_string(*opts.opt_level));
  }
  if (opts.strip_debug) {
    parsed.base_flags.push_back("-g0");
  }
  if (opts.strip_split_lto && has_lto) {
    parsed.base_flags.push_back("-fno-split-lto-unit");
    parsed.base_flags.push_back("-fno-whole-program-vtables");
  }
  if (opts.strip_sanitizers && has_array_bounds_san) {
    parsed.base_flags.push_back("-fno-sanitize=array-bounds");
  }
  if (opts.suppress_warnings) {
    parsed.base_flags.push_back("-w");
  }
  for (const auto& ef : opts.extra_flags) {
    parsed.base_flags.push_back(ef);
  }

  return parsed;
}

std::string makeDirectCompileCmd(const ParsedCompileCmd& parsed, const std::string& out_obj) {
  std::string cmd = parsed.compiler_tok;
  if (!parsed.base_flags.empty()) {
    cmd.push_back(' ');
    cmd.append(joinShellTokens(parsed.base_flags));
  }
  if (parsed.saw_dash_c) cmd.append(" -c");
  cmd.push_back(' ');
  cmd.append(parsed.input_tok);
  cmd.append(" -o ");
  cmd.append(shellQuote(out_obj));
  return cmd;
}

struct PreambleSplit {
  size_t end_offset = 0;   // Byte offset into source right after the last preamble line
  size_t line_count = 0;   // Number of lines K in preamble (body starts on line K+1)
  size_t include_count = 0;
};

bool endsWithUnescapedBackslash(std::string_view line) {
  size_t count = 0;
  for (size_t i = line.size(); i > 0 && line[i - 1] == '\\'; --i) ++count;
  return (count % 2) == 1;
}

// Splits the contiguous leading preamble (comments, blanks, #include, #pragma, #define/#undef,
// and balanced #if..#endif wrappers around includes). Stops right after the last #include
// (or its enclosing #endif) so trailing comments/file-local #defines remain in the body.
PreambleSplit splitSourcePreamble(std::string_view content) {
  PreambleSplit res;
  bool in_block_comment = false;
  bool in_line_continuation = false;
  int pp_depth = 0;
  size_t pending_includes = 0;
  size_t line_num = 0;
  size_t pos = 0;

  while (pos < content.size()) {
    size_t nl = content.find('\n', pos);
    size_t line_end = (nl == std::string_view::npos) ? content.size() : (nl + 1);
    std::string_view raw_line = content.substr(pos, line_end - pos);
    std::string_view line = raw_line;
    if (!line.empty() && line.back() == '\n') line.remove_suffix(1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    ++line_num;

    size_t i = 0;
    bool only_comments_or_ws = true;

    if (in_line_continuation) {
      in_line_continuation = endsWithUnescapedBackslash(line);
    } else {
      auto skipWs = [&]() {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
      };
      if (in_block_comment) {
        size_t close = line.find("*/");
        if (close == std::string_view::npos) {
          i = line.size();
        } else {
          in_block_comment = false;
          i = close + 2;
        }
      }
      if (!in_block_comment) {
        skipWs();
        if (i < line.size() && line[i] == '#') {
          ++i;
          skipWs();
          size_t dstart = i;
          while (i < line.size() && std::isalpha(static_cast<unsigned char>(line[i])) ) ++i;
          // Allow underscore in include_next.
          while (i < line.size() &&
                 (std::isalnum(static_cast<unsigned char>(line[i])) || line[i] == '_')) {
            ++i;
          }
          std::string_view dir = line.substr(dstart, i - dstart);
          if (dir == "include" || dir == "include_next") {
            ++pending_includes;
          } else if (dir == "if" || dir == "ifdef" || dir == "ifndef") {
            ++pp_depth;
          } else if (dir == "elif" || dir == "elifdef" || dir == "elifndef" || dir == "else") {
            if (pp_depth <= 0) {
              only_comments_or_ws = false;
            }
          } else if (dir == "endif") {
            if (pp_depth <= 0) {
              only_comments_or_ws = false;
            } else {
              --pp_depth;
            }
          } else if (dir == "pragma" || dir == "define" || dir == "undef" ||
                     dir == "error" || dir == "warning" || dir.empty()) {
            // Allowed inside preamble before/between #includes.
          } else {
            only_comments_or_ws = false;
          }
          if (only_comments_or_ws) {
            in_line_continuation = endsWithUnescapedBackslash(line);
          }
        } else {
          // Consume only whitespace and comments on this line.
          while (i < line.size()) {
            skipWs();
            if (i >= line.size()) break;
            if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '/') {
              break;
            }
            if (i + 1 < line.size() && line[i] == '/' && line[i + 1] == '*') {
              size_t close = line.find("*/", i + 2);
              if (close == std::string_view::npos) {
                in_block_comment = true;
                break;
              }
              i = close + 2;
              continue;
            }
            only_comments_or_ws = false;
            break;
          }
        }
      }
    }

    if (!only_comments_or_ws) break;

    if (!in_block_comment && !in_line_continuation && pp_depth == 0 &&
        pending_includes > res.include_count) {
      res.end_offset = line_end;
      res.line_count = line_num;
      res.include_count = pending_includes;
    }

    pos = line_end;
  }

  return res;
}

bool getFileMtimeNs(const fs::path& p, int64_t& mtime_ns_out) {
  struct stat st {};
  if (stat(p.c_str(), &st) != 0) return false;
  mtime_ns_out = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                 static_cast<int64_t>(st.st_mtim.tv_nsec);
  return true;
}

bool parseDepfile(const fs::path& dep_path, std::vector<std::string>& deps_out) {
  std::string content;
  if (!readFileToString(dep_path, content)) return false;

  // Skip target prefix up to the first unescaped ':'.
  size_t i = 0;
  bool found_colon = false;
  while (i < content.size()) {
    if (content[i] == '\\' && i + 1 < content.size()) {
      i += 2;
      continue;
    }
    if (content[i] == ':') {
      ++i;
      found_colon = true;
      break;
    }
    ++i;
  }
  if (!found_colon) return false;

  std::string cur;
  while (i < content.size()) {
    char c = content[i];
    if (c == '\\' && i + 1 < content.size()) {
      char n = content[i + 1];
      if (n == '\n') {
        i += 2;
        continue;
      }
      if (n == '\r' && i + 2 < content.size() && content[i + 2] == '\n') {
        i += 3;
        continue;
      }
      if (n == ' ' || n == '#' || n == '\\' || n == ':') {
        cur.push_back(n);
        i += 2;
        continue;
      }
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      if (!cur.empty()) {
        deps_out.push_back(std::move(cur));
        cur.clear();
      }
      ++i;
      continue;
    }
    cur.push_back(c);
    ++i;
  }
  if (!cur.empty()) deps_out.push_back(std::move(cur));
  return true;
}

bool isPchFresh(const fs::path& pch_path,
                const fs::path& dep_path,
                const std::string& work_dir,
                const fs::path& compiler_abs,
                const std::vector<std::string>& pcm_files) {
  int64_t pch_mtime = 0;
  if (!getFileMtimeNs(pch_path, pch_mtime)) return false;

  int64_t compiler_mtime = 0;
  if (!compiler_abs.empty() && getFileMtimeNs(compiler_abs, compiler_mtime) &&
      compiler_mtime > pch_mtime) {
    return false;
  }

  for (const auto& pcm : pcm_files) {
    fs::path p(pcm);
    if (p.is_relative() && !work_dir.empty()) p = fs::path(work_dir) / p;
    int64_t m = 0;
    if (!getFileMtimeNs(p, m) || m > pch_mtime) return false;
  }

  std::vector<std::string> deps;
  if (!parseDepfile(dep_path, deps)) return false;
  for (const auto& d : deps) {
    fs::path p(d);
    if (p.is_relative() && !work_dir.empty()) p = fs::path(work_dir) / p;
    int64_t m = 0;
    if (!getFileMtimeNs(p, m) || m > pch_mtime) return false;
  }
  return true;
}

void touchAtimeOnly(const fs::path& p) {
  struct timespec ts[2];
  ts[0].tv_sec = 0;
  ts[0].tv_nsec = UTIME_NOW;
  ts[1].tv_sec = 0;
  ts[1].tv_nsec = UTIME_OMIT;
  (void)utimensat(AT_FDCWD, p.c_str(), ts, 0);
}

uint64_t resolvePchCacheBudgetBytes() {
  if (const char* env = std::getenv("LLVMVM_PCH_CACHE_MAX_MB"); env && *env) {
    try {
      uint64_t mb = std::stoull(env);
      return mb * 1024ULL * 1024ULL;
    } catch (...) {
    }
  }
  return kDefaultPchCacheMaxBytes;
}

std::string resolvePchCacheDir(const FastCompileOptions& opts) {
  if (!opts.pch_dir.empty()) return opts.pch_dir;
  if (const char* env = std::getenv("LLVMVM_PCH_CACHE_DIR"); env && *env) {
    return env;
  }
  fs::path base = fs::path(defaultObjectCacheDir()).parent_path();
  return (base / "pch").string();
}

void evictPchCacheIfNeeded(const fs::path& pch_dir,
                           const std::unordered_set<std::string>& protected_paths) {
  const uint64_t budget = resolvePchCacheBudgetBytes();
  if (budget == 0) return;

  struct Entry {
    fs::path path;
    uint64_t size = 0;
    int64_t atime_ns = 0;
  };
  std::vector<Entry> entries;
  uint64_t total = 0;
  std::error_code ec;
  for (const auto& de : fs::directory_iterator(pch_dir, ec)) {
    if (!de.is_regular_file(ec)) continue;
    if (de.path().extension() != ".pch") continue;
    struct stat st {};
    if (stat(de.path().c_str(), &st) != 0) continue;
    uint64_t sz = static_cast<uint64_t>(std::max<off_t>(0, st.st_size));
    int64_t at = static_cast<int64_t>(st.st_atim.tv_sec) * 1000000000LL +
                 static_cast<int64_t>(st.st_atim.tv_nsec);
    total += sz;
    entries.push_back({de.path(), sz, at});
  }
  if (total <= budget) return;

  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.atime_ns < b.atime_ns; });
  for (const auto& e : entries) {
    if (total <= budget) break;
    if (protected_paths.contains(e.path.string())) continue;
    fs::remove(e.path, ec);
    fs::remove(e.path.string() + ".d", ec);
    fs::remove(e.path.string() + ".hh", ec);
    fs::remove(e.path.string() + ".h", ec);
    fs::remove(e.path.string() + ".seen", ec);
    total = (total >= e.size) ? (total - e.size) : 0;
  }
}

int runShellCommandInDir(const std::string& work_dir,
                         const std::string& cmd,
                         std::string& combined_output) {
  int pipefd[2];
  if (pipe(pipefd) != 0) return -1;

  pid_t pid = fork();
  if (pid < 0) {
    close(pipefd[0]);
    close(pipefd[1]);
    return -1;
  }
  if (pid == 0) {
    close(pipefd[0]);
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[1]);
    if (!work_dir.empty() && chdir(work_dir.c_str()) != 0) {
      std::perror("chdir");
      _exit(127);
    }
    execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }

  close(pipefd[1]);
  combined_output.clear();
  char buf[4096];
  while (true) {
    ssize_t n = read(pipefd[0], buf, sizeof(buf));
    if (n > 0) combined_output.append(buf, static_cast<size_t>(n));
    else if (n == 0) break;
    else if (errno != EINTR) break;
  }
  close(pipefd[0]);

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return 128 + WTERMSIG(status);
}

int runShellCommandStreaming(const std::string& work_dir, const std::string& cmd) {
  std::cout << std::flush;
  std::cerr << std::flush;
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    if (!work_dir.empty() && chdir(work_dir.c_str()) != 0) {
      std::perror("chdir");
      _exit(127);
    }
    execl("/bin/sh", "sh", "-c", cmd.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  return 128 + WTERMSIG(status);
}

// ===========================================================================
// Target Link-Edge Discovery (`llvmvm-ctl build-objs`)
// ===========================================================================

struct NinjaLinkEdge {
  std::string output;
  std::string rule;
  std::string source_ninja;
  // Raw Ninja-escaped tokens (so `$ ` / `$:` remain valid when emitted in a wrapper).
  std::vector<std::string> explicit_inputs;
  std::vector<std::string> implicit_inputs;
  std::vector<std::string> order_only_inputs;
  std::vector<std::string> solibs;
};

bool isLinkRuleName(std::string_view rule) {
  return rule == "link" || rule == "solink" || rule == "solink_module" ||
         rule.ends_with("_link") || rule.ends_with("_solink") ||
         rule.ends_with("_solink_module") ||
         rule.find("LINKER") != std::string_view::npos;
}

size_t findUnescapedColon(std::string_view s, size_t start) {
  for (size_t i = start; i < s.size(); ++i) {
    if (s[i] == '$' && i + 1 < s.size()) {
      ++i;
      continue;
    }
    if (s[i] == ':') return i;
  }
  return std::string_view::npos;
}

// Splits a Ninja token list on unescaped ASCII whitespace while keeping raw `$` escapes intact.
std::vector<std::string> splitNinjaRawTokens(std::string_view s) {
  std::vector<std::string> toks;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    if (i >= s.size()) break;
    size_t start = i;
    while (i < s.size()) {
      if (s[i] == '$' && i + 1 < s.size()) {
        i += 2;
        continue;
      }
      if (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n') break;
      ++i;
    }
    toks.emplace_back(s.substr(start, i - start));
  }
  return toks;
}

std::string stripDotSlash(std::string_view s) {
  while (s.starts_with("./")) s.remove_prefix(2);
  return std::string(s);
}

// Fast logical-line scanner backed by a single file read (handles 1-2 MB link lines cheaply).
template <typename Callback>
bool scanNinjaLogicalLines(const fs::path& file_path, Callback&& cb) {
  std::string content;
  if (!readFileToString(file_path, content)) return false;
  std::string cur;
  bool continuing = false;
  size_t pos = 0;
  const size_t sz = content.size();
  while (pos < sz) {
    size_t nl = content.find('\n', pos);
    size_t end = (nl == std::string::npos) ? sz : nl;
    size_t next_pos = (nl == std::string::npos) ? sz : (nl + 1);
    std::string_view line(content.data() + pos, end - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pos = next_pos;

    if (!continuing) {
      size_t td = 0;
      for (size_t k = line.size(); k > 0 && line[k - 1] == '$'; --k) ++td;
      if ((td % 2) == 0) {
        if (!cb(line)) return true;
        continue;
      }
      cur.assign(line.data(), line.size() - 1);
      continuing = true;
    } else {
      size_t first = 0;
      while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
      cur.append(line.data() + first, line.size() - first);
      size_t td = 0;
      for (size_t k = cur.size(); k > 0 && cur[k - 1] == '$'; --k) ++td;
      if ((td % 2) == 1) {
        cur.pop_back();
      } else {
        continuing = false;
        bool keep_going = cb(std::string_view(cur));
        cur.clear();
        if (!keep_going) return true;
      }
    }
  }
  if (continuing && !cur.empty()) (void)cb(std::string_view(cur));
  return true;
}

bool matchLhsCandidates(std::string_view lhs,
                        const std::unordered_set<std::string>& candidates,
                        std::string& matched_out) {
  // Ignore implicit outputs after ` | `.
  auto toks = splitNinjaRawTokens(lhs);
  for (const auto& rt : toks) {
    if (rt == "|") break;
    std::string u = unescapeNinjaToken(rt);
    if (candidates.contains(u) || candidates.contains(stripDotSlash(u))) {
      matched_out = std::move(u);
      return true;
    }
  }
  return false;
}

struct TopNinjaScan {
  std::vector<std::string> subninjas;
  std::unordered_map<std::string, std::vector<std::string>> phony_edges;
  std::optional<NinjaLinkEdge> direct_link_edge;
};

void scanNinjaFileForLinkOrGraph(const fs::path& file_path,
                                 const std::string& rel_label,
                                 const std::unordered_set<std::string>& candidates,
                                 bool collect_graph,
                                 TopNinjaScan& out) {
  bool in_matched_link = false;
  NinjaLinkEdge cur_edge;

  auto flushEdge = [&]() {
    if (in_matched_link && !out.direct_link_edge.has_value()) {
      out.direct_link_edge = std::move(cur_edge);
    }
    in_matched_link = false;
    cur_edge = NinjaLinkEdge{};
  };

  scanNinjaLogicalLines(file_path, [&](std::string_view line) -> bool {
    if (in_matched_link) {
      if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
        std::string t = trim(line);
        if (t.starts_with("solibs")) {
          size_t eq = t.find('=');
          if (eq != std::string::npos &&
              trim(std::string_view(t).substr(0, eq)) == "solibs") {
            for (auto& st : splitNinjaRawTokens(std::string_view(t).substr(eq + 1))) {
              if (!st.empty() && st[0] != '-') cur_edge.solibs.push_back(std::move(st));
            }
          }
        }
        return true;
      }
      flushEdge();
      if (!collect_graph && out.direct_link_edge.has_value()) return false;
    }

    if (line.empty() || line[0] == '#') return true;
    if (collect_graph && (line.starts_with("subninja ") || line.starts_with("include "))) {
      size_t sp = line.find(' ');
      std::string sub = unescapeNinjaToken(trim(line.substr(sp + 1)));
      if (!sub.empty()) out.subninjas.push_back(std::move(sub));
      return true;
    }
    if (!line.starts_with("build ")) return true;

    size_t colon = findUnescapedColon(line, 6);
    if (colon == std::string_view::npos) return true;
    std::string_view lhs = line.substr(6, colon - 6);
    std::string_view rhs = line.substr(colon + 1);
    while (!rhs.empty() && (rhs.front() == ' ' || rhs.front() == '\t')) rhs.remove_prefix(1);
    size_t rule_end = 0;
    while (rule_end < rhs.size() && rhs[rule_end] != ' ' && rhs[rule_end] != '\t') ++rule_end;
    std::string_view rule = rhs.substr(0, rule_end);
    std::string_view deps_sv = rhs.substr(rule_end);

    if (collect_graph && rule == "phony") {
      auto lhs_toks = splitNinjaRawTokens(lhs);
      auto dep_toks = splitNinjaRawTokens(deps_sv);
      std::vector<std::string> deps;
      deps.reserve(dep_toks.size());
      for (const auto& dt : dep_toks) {
        if (dt == "|" || dt == "||" || dt == "|@") continue;
        deps.push_back(unescapeNinjaToken(dt));
      }
      for (const auto& lt : lhs_toks) {
        if (lt == "|") break;
        out.phony_edges[unescapeNinjaToken(lt)] = deps;
      }
      return true;
    }

    if (!out.direct_link_edge.has_value() && isLinkRuleName(rule)) {
      std::string matched;
      if (matchLhsCandidates(lhs, candidates, matched)) {
        cur_edge.output = std::move(matched);
        cur_edge.rule = std::string(rule);
        cur_edge.source_ninja = rel_label;
        auto dep_toks = splitNinjaRawTokens(deps_sv);
        int section = 0;  // 0=explicit, 1=implicit (|), 2=order-only (||), 3=validations (|@)
        for (auto& dt : dep_toks) {
          if (dt == "|") { section = 1; continue; }
          if (dt == "||") { section = 2; continue; }
          if (dt == "|@") { section = 3; continue; }
          if (section == 0) cur_edge.explicit_inputs.push_back(std::move(dt));
          else if (section == 1) cur_edge.implicit_inputs.push_back(std::move(dt));
          else if (section == 2) cur_edge.order_only_inputs.push_back(std::move(dt));
        }
        in_matched_link = true;
      }
    }
    return true;
  });
  flushEdge();
}

Result<NinjaLinkEdge> findNinjaLinkEdge(const fs::path& abs_out, const std::string& target) {
  std::error_code ec;
  fs::path build_ninja = abs_out / "build.ninja";
  if (!fs::exists(build_ninja, ec)) {
    return Error::make(ErrorCode::NotFound,
                       "build.ninja not found in '" + abs_out.string() + "'");
  }

  std::unordered_set<std::string> candidates;
  auto addCand = [&](std::string_view s) {
    if (s.empty()) return;
    candidates.emplace(s);
    std::string clean = stripDotSlash(s);
    if (!clean.empty()) {
      candidates.insert(clean);
      if (clean.find('/') == std::string::npos) candidates.insert("./" + clean);
    }
  };
  addCand(target);

  TopNinjaScan top;
  scanNinjaFileForLinkOrGraph(build_ninja, "build.ninja", candidates, /*collect_graph=*/true, top);

  std::vector<std::string> obj_subninjas;
  std::vector<std::string> other_subninjas;
  for (const auto& sub : top.subninjas) {
    if (sub == "toolchain.ninja" || sub.ends_with("/toolchain.ninja")) {
      TopNinjaScan tc;
      scanNinjaFileForLinkOrGraph(abs_out / sub, sub, candidates, /*collect_graph=*/true, tc);
      for (auto& [k, v] : tc.phony_edges) top.phony_edges[k] = std::move(v);
      if (!top.direct_link_edge && tc.direct_link_edge) {
        top.direct_link_edge = std::move(tc.direct_link_edge);
      }
      for (auto& s : tc.subninjas) {
        if (s.starts_with("obj/")) obj_subninjas.push_back(std::move(s));
        else other_subninjas.push_back(std::move(s));
      }
    } else if (sub.starts_with("obj/")) {
      obj_subninjas.push_back(sub);
    } else {
      other_subninjas.push_back(sub);
    }
  }

  // Expand phony alias chains (e.g. content/test:content_unittests -> ./content_unittests).
  std::vector<std::string> queue(candidates.begin(), candidates.end());
  for (size_t qi = 0; qi < queue.size(); ++qi) {
    auto it = top.phony_edges.find(queue[qi]);
    if (it == top.phony_edges.end()) continue;
    for (const auto& dep : it->second) {
      if (candidates.insert(dep).second) queue.push_back(dep);
      std::string clean = stripDotSlash(dep);
      if (!clean.empty() && candidates.insert(clean).second) queue.push_back(clean);
      if (clean.find('/') == std::string::npos) {
        std::string ds = "./" + clean;
        if (candidates.insert(ds).second) queue.push_back(ds);
      }
    }
  }

  if (top.direct_link_edge) return std::move(*top.direct_link_edge);

  // Re-check build.ninja in case phony expansion added a new candidate name for a link edge there.
  {
    TopNinjaScan recheck;
    scanNinjaFileForLinkOrGraph(build_ninja, "build.ninja", candidates, false, recheck);
    if (recheck.direct_link_edge) return std::move(*recheck.direct_link_edge);
  }

  // Prioritize subninjas whose filename matches any candidate basename (or `<bn>_*`, e.g. chrome_initial).
  std::unordered_set<std::string> basenames;
  for (const auto& c : candidates) {
    std::string b = fs::path(c).filename().string();
    if (b.empty()) continue;
    basenames.insert(b);
    if (size_t col = b.find(':'); col != std::string::npos && col + 1 < b.size()) {
      basenames.insert(b.substr(col + 1));
    }
  }

  std::vector<std::string> priority;
  std::vector<std::string> remaining;
  for (const auto& sub : obj_subninjas) {
    std::string fname = fs::path(sub).filename().string();
    if (fname.ends_with(".ninja")) fname.resize(fname.size() - 6);
    bool likely = basenames.contains(fname);
    if (!likely) {
      for (const auto& bn : basenames) {
        if (fname.starts_with(bn + "_")) { likely = true; break; }
      }
    }
    if (likely) priority.push_back(sub);
    else remaining.push_back(sub);
  }
  for (const auto& sub : other_subninjas) remaining.push_back(sub);

  for (const auto& sub : priority) {
    TopNinjaScan sr;
    scanNinjaFileForLinkOrGraph(abs_out / sub, sub, candidates, false, sr);
    if (sr.direct_link_edge) return std::move(*sr.direct_link_edge);
  }

  // Parallel substring-prefiltered scan across remaining subninjas.
  std::vector<std::string> needles;
  for (const auto& c : candidates) {
    if (c.starts_with("phony/")) continue;
    needles.push_back("build " + c + ":");
    needles.push_back("build " + c + " ");
  }

  std::optional<NinjaLinkEdge> found;
  std::mutex found_mu;
  std::atomic<bool> stop{false};
  std::atomic<size_t> next_idx{0};
  const size_t nthreads =
      std::min<size_t>(std::max<size_t>(1, remaining.size()),
                       std::max<size_t>(1, std::thread::hardware_concurrency()));
  std::vector<std::thread> workers;
  workers.reserve(nthreads);
  for (size_t t = 0; t < nthreads; ++t) {
    workers.emplace_back([&]() {
      std::string raw;
      while (!stop.load(std::memory_order_acquire)) {
        size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
        if (idx >= remaining.size()) break;
        const std::string& sub = remaining[idx];
        fs::path p = abs_out / sub;
        if (!readFileToString(p, raw)) continue;
        bool hit = false;
        for (const auto& nd : needles) {
          if (raw.find(nd) != std::string::npos) { hit = true; break; }
        }
        if (!hit) continue;
        TopNinjaScan sr;
        scanNinjaFileForLinkOrGraph(p, sub, candidates, false, sr);
        if (sr.direct_link_edge) {
          std::lock_guard<std::mutex> lk(found_mu);
          if (!found) found = std::move(sr.direct_link_edge);
          stop.store(true, std::memory_order_release);
          break;
        }
      }
    });
  }
  for (auto& w : workers) w.join();

  if (found) return std::move(*found);

  // Fallback for shared-library targets passed without `lib` prefix or `.so` suffix.
  std::string clean_target = stripDotSlash(target);
  if (!clean_target.empty() && clean_target.find('/') == std::string::npos &&
      !clean_target.ends_with(".so") && !clean_target.starts_with("lib")) {
    return findNinjaLinkEdge(abs_out, "lib" + clean_target + ".so");
  }

  return Error::make(ErrorCode::NotFound,
                     "could not locate link build edge for target '" + target +
                         "' in '" + abs_out.string() + "'");
}

std::string sanitizeNinjaIdent(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') out.push_back(c);
    else out.push_back('_');
  }
  return out.empty() ? "target" : out;
}

std::optional<std::string> findLlvmvmIndexBinary() {
  std::error_code ec;
  fs::path self = fs::canonical("/proc/self/exe", ec);
  if (!ec) {
    fs::path sibling = self.parent_path() / "llvmvm-index";
    if (access(sibling.c_str(), X_OK) == 0) return sibling.string();
  }
  return findExecutableOnPath("llvmvm-index");
}

std::string resolveNinjaTool() {
  if (const char* env_ninja = std::getenv("NINJA"); env_ninja && *env_ninja) {
    return env_ninja;
  }
  if (auto an = findExecutableOnPath("autoninja")) return *an;
  if (auto nj = findExecutableOnPath("ninja")) return *nj;
  return "ninja";
}

struct NinjaGenRuleInfo {
  std::string command;
  std::string depfile;
  bool has_rspfile = false;
};

struct NinjaGenEdgeInfo {
  std::string output;
  std::string rule;
  std::vector<std::string> explicit_inputs;
  std::vector<std::string> implicit_inputs;
  std::vector<std::string> order_only_inputs;
  std::unordered_map<std::string, std::string> edge_vars;
};

struct NinjaRegenPlan {
  std::string output;
  std::string depfile;
  std::string command;
  std::string description;
  bool fallback_to_ninja = false;
  std::vector<std::string> inputs;       // explicit + implicit (checked for existence & mtime)
  std::vector<std::string> order_only;   // checked for existence only
};

void parseRulesDetailedFromNinja(const fs::path& ninja_file,
                                 std::unordered_map<std::string, NinjaGenRuleInfo>& rules,
                                 std::unordered_map<std::string, std::string>& global_vars) {
  std::vector<std::string> lines;
  if (!readNinjaLogicalLines(ninja_file, lines)) return;
  std::string cur_rule;
  for (const auto& line : lines) {
    if (line.empty() || line[0] == '#') continue;
    if (line.starts_with("rule ")) {
      cur_rule = trim(std::string_view(line).substr(5));
      continue;
    }
    if ((line[0] == ' ' || line[0] == '\t') && !cur_rule.empty()) {
      std::string t = trim(line);
      size_t eq = t.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(t).substr(0, eq));
        std::string v = trim(std::string_view(t).substr(eq + 1));
        if (k == "command") rules[cur_rule].command = std::move(v);
        else if (k == "depfile") rules[cur_rule].depfile = std::move(v);
        else if (k == "rspfile") rules[cur_rule].has_rspfile = true;
      }
      continue;
    }
    cur_rule.clear();
    if (!line.starts_with("build ") && !line.starts_with("subninja ") &&
        !line.starts_with("include ") && !line.starts_with("pool ") &&
        !line.starts_with("default ")) {
      size_t eq = line.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(line).substr(0, eq));
        std::string v = trim(std::string_view(line).substr(eq + 1));
        if (!k.empty()) global_vars[k] = std::move(v);
      }
    }
  }
}

// Streams `build.ninja` to locate the generator edge for `build.ninja` (following a `phony`
// alias such as `build build.ninja: phony build.ninja.stamp`). Stops as soon as the edge and
// its rule are resolved (e.g. line ~20 for GN, avoiding reading multi-MB build.ninja files).
std::optional<NinjaRegenPlan> findNinjaRegenPlan(const fs::path& abs_out) {
  std::ifstream in(abs_out / "build.ninja");
  if (!in) return std::nullopt;

  std::unordered_map<std::string, NinjaGenRuleInfo> rules;
  std::unordered_map<std::string, std::string> rule_descs;
  std::unordered_map<std::string, std::string> global_vars;
  std::unordered_map<std::string, NinjaGenEdgeInfo> tracked_edges;
  std::vector<std::string> includes;

  std::string cur_rule;
  std::string cur_edge_key;
  std::string watched_stamp = "build.ninja.stamp";

  auto resolveFinalEdge = [&]() -> const NinjaGenEdgeInfo* {
    auto it = tracked_edges.find("build.ninja");
    if (it == tracked_edges.end()) return nullptr;
    const NinjaGenEdgeInfo* e = &it->second;
    if (e->rule == "phony" && !e->explicit_inputs.empty()) {
      std::string next = stripDotSlash(e->explicit_inputs.front());
      watched_stamp = next;
      auto it2 = tracked_edges.find(next);
      if (it2 == tracked_edges.end()) return nullptr;
      e = &it2->second;
    }
    return (e->rule != "phony") ? e : nullptr;
  };

  auto hasCompletePlan = [&]() -> bool {
    const NinjaGenEdgeInfo* e = resolveFinalEdge();
    if (!e) return false;
    auto rit = rules.find(e->rule);
    return rit != rules.end() && !rit->second.command.empty();
  };

  std::string raw;
  std::string cur;
  bool continuing = false;
  while (std::getline(in, raw)) {
    if (!raw.empty() && raw.back() == '\r') raw.pop_back();
    if (continuing) {
      size_t first = 0;
      while (first < raw.size() && (raw[first] == ' ' || raw[first] == '\t')) ++first;
      cur.append(raw.data() + first, raw.size() - first);
    } else {
      cur = std::move(raw);
    }
    size_t td = 0;
    for (size_t k = cur.size(); k > 0 && cur[k - 1] == '$'; --k) ++td;
    if ((td % 2) == 1) {
      cur.pop_back();
      continuing = true;
      continue;
    }
    continuing = false;

    const std::string& line = cur;
    if (line.empty() || line[0] == '#') continue;

    if (line[0] == ' ' || line[0] == '\t') {
      std::string t = trim(line);
      size_t eq = t.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(t).substr(0, eq));
        std::string v = trim(std::string_view(t).substr(eq + 1));
        if (!cur_rule.empty()) {
          if (k == "command") rules[cur_rule].command = std::move(v);
          else if (k == "depfile") rules[cur_rule].depfile = std::move(v);
          else if (k == "description") rule_descs[cur_rule] = std::move(v);
          else if (k == "rspfile") rules[cur_rule].has_rspfile = true;
        } else if (!cur_edge_key.empty()) {
          tracked_edges[cur_edge_key].edge_vars[k] = std::move(v);
        }
      }
      continue;
    }

    // Finished previous indented rule/edge block — check if we already have everything!
    if (!cur_rule.empty() || !cur_edge_key.empty()) {
      cur_rule.clear();
      cur_edge_key.clear();
      if (hasCompletePlan()) break;
    }

    if (line.starts_with("rule ")) {
      cur_rule = trim(std::string_view(line).substr(5));
      continue;
    }
    if (line.starts_with("include ")) {
      std::string inc = unescapeNinjaToken(trim(std::string_view(line).substr(8)));
      if (!inc.empty()) includes.push_back(std::move(inc));
      continue;
    }
    if (line.starts_with("build ")) {
      // Fast pre-check before tokenizing huge unrelated build lines.
      size_t colon = findUnescapedColon(line, 6);
      if (colon == std::string_view::npos) continue;
      std::string_view lhs = std::string_view(line).substr(6, colon - 6);
      std::string matched_key;
      for (const auto& lt : splitNinjaRawTokens(lhs)) {
        if (lt == "|") break;
        std::string clean = stripDotSlash(unescapeNinjaToken(lt));
        if (clean == "build.ninja" || clean == watched_stamp ||
            clean.starts_with("build.ninja.")) {
          matched_key = std::move(clean);
          break;
        }
      }
      if (matched_key.empty()) continue;

      std::string_view rhs = std::string_view(line).substr(colon + 1);
      while (!rhs.empty() && (rhs.front() == ' ' || rhs.front() == '\t')) rhs.remove_prefix(1);
      size_t rule_end = 0;
      while (rule_end < rhs.size() && rhs[rule_end] != ' ' && rhs[rule_end] != '\t') ++rule_end;
      std::string rule(rhs.substr(0, rule_end));
      std::string_view deps_sv = rhs.substr(rule_end);

      NinjaGenEdgeInfo ei;
      ei.output = matched_key;
      ei.rule = std::move(rule);
      int section = 0;
      for (const auto& dt : splitNinjaRawTokens(deps_sv)) {
        if (dt == "|") { section = 1; continue; }
        if (dt == "||") { section = 2; continue; }
        if (dt == "|@") { section = 3; continue; }
        std::string u = unescapeNinjaToken(dt);
        if (section == 0) ei.explicit_inputs.push_back(std::move(u));
        else if (section == 1) ei.implicit_inputs.push_back(std::move(u));
        else if (section == 2) ei.order_only_inputs.push_back(std::move(u));
      }
      if (matched_key == "build.ninja" && ei.rule == "phony" && !ei.explicit_inputs.empty()) {
        watched_stamp = stripDotSlash(ei.explicit_inputs.front());
      }
      tracked_edges[matched_key] = std::move(ei);
      cur_edge_key = matched_key;
      continue;
    }
    if (!line.starts_with("subninja ") && !line.starts_with("pool ") &&
        !line.starts_with("default ")) {
      size_t eq = line.find('=');
      if (eq != std::string::npos) {
        std::string k = trim(std::string_view(line).substr(0, eq));
        std::string v = trim(std::string_view(line).substr(eq + 1));
        if (!k.empty()) global_vars[k] = std::move(v);
      }
    }
  }

  const NinjaGenEdgeInfo* final_edge = resolveFinalEdge();
  if (!final_edge) return std::nullopt;

  // If the rule came from an `include` file (e.g. CMakeFiles/rules.ninja), load it now.
  if (!rules.contains(final_edge->rule) || rules[final_edge->rule].command.empty()) {
    std::error_code ec;
    for (const auto& inc : includes) {
      fs::path inc_p = fs::path(inc).is_absolute() ? fs::path(inc) : (abs_out / inc);
      if (fs::exists(inc_p, ec)) {
        parseRulesDetailedFromNinja(inc_p, rules, global_vars);
      }
    }
  }

  NinjaRegenPlan plan;
  plan.output = final_edge->output;
  plan.inputs = final_edge->explicit_inputs;
  plan.inputs.insert(plan.inputs.end(), final_edge->implicit_inputs.begin(),
                     final_edge->implicit_inputs.end());
  plan.order_only = final_edge->order_only_inputs;

  std::unordered_map<std::string, std::string> ev = final_edge->edge_vars;
  ev["out"] = final_edge->output;
  {
    std::string in_joined;
    for (size_t i = 0; i < final_edge->explicit_inputs.size(); ++i) {
      if (i > 0) in_joined.push_back(' ');
      in_joined.append(final_edge->explicit_inputs[i]);
    }
    ev["in"] = std::move(in_joined);
  }
  const std::unordered_map<std::string, std::string> empty_file_vars;

  auto rit = rules.find(final_edge->rule);
  std::string raw_depfile;
  if (auto dit = ev.find("depfile"); dit != ev.end()) {
    raw_depfile = dit->second;
  } else if (rit != rules.end()) {
    raw_depfile = rit->second.depfile;
  }
  if (!raw_depfile.empty()) {
    plan.depfile = expandNinjaExpr(raw_depfile, ev, empty_file_vars, global_vars);
  }
  if (auto dsit = rule_descs.find(final_edge->rule); dsit != rule_descs.end()) {
    plan.description = dsit->second;
  }

  if (rit == rules.end() || rit->second.command.empty() || rit->second.has_rspfile) {
    plan.fallback_to_ninja = true;
  } else {
    plan.command = expandNinjaExpr(rit->second.command, ev, empty_file_vars, global_vars);
  }
  return plan;
}

struct RegenStatus {
  bool stale = false;
  std::string reason;
  double check_ms = 0.0;
};

RegenStatus checkNinjaRegenNeeded(const fs::path& abs_out, const NinjaRegenPlan& plan) {
  RegenStatus st;
  const auto t0 = std::chrono::steady_clock::now();
  auto done = [&]() {
    st.check_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return st;
  };

  int64_t out_mtime = 0;
  fs::path out_p = fs::path(plan.output).is_absolute() ? fs::path(plan.output)
                                                       : (abs_out / plan.output);
  if (!getFileMtimeNs(out_p, out_mtime)) {
    st.stale = true;
    st.reason = "missing output: " + plan.output;
    return done();
  }

  std::vector<std::string> all_deps = plan.inputs;
  if (!plan.depfile.empty()) {
    fs::path dep_p = fs::path(plan.depfile).is_absolute() ? fs::path(plan.depfile)
                                                          : (abs_out / plan.depfile);
    std::vector<std::string> df_deps;
    if (!parseDepfile(dep_p, df_deps)) {
      st.stale = true;
      st.reason = "missing/unreadable depfile: " + plan.depfile;
      return done();
    }
    all_deps.reserve(all_deps.size() + df_deps.size());
    for (auto& d : df_deps) all_deps.push_back(std::move(d));
  }

  int dirfd = open(abs_out.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dirfd < 0) return done();

  auto checkRange = [&](size_t begin, size_t end, std::atomic<bool>& found,
                        std::mutex& rmu, std::string& reason_out) {
    struct stat sb {};
    for (size_t i = begin; i < end; ++i) {
      if ((i & 63) == 0 && found.load(std::memory_order_relaxed)) return;
      const std::string& dep = all_deps[i];
      if (fstatat(dirfd, dep.c_str(), &sb, 0) != 0) {
        if (!found.exchange(true, std::memory_order_acq_rel)) {
          std::lock_guard<std::mutex> lk(rmu);
          reason_out = "missing: " + dep;
        }
        return;
      }
      int64_t m = static_cast<int64_t>(sb.st_mtim.tv_sec) * 1000000000LL +
                  static_cast<int64_t>(sb.st_mtim.tv_nsec);
      if (m > out_mtime) {
        if (!found.exchange(true, std::memory_order_acq_rel)) {
          std::lock_guard<std::mutex> lk(rmu);
          reason_out = "modified: " + dep;
        }
        return;
      }
    }
  };

  std::atomic<bool> found{false};
  std::mutex rmu;
  if (all_deps.size() >= 1024) {
    const size_t nthreads =
        std::min<size_t>(8, std::max<size_t>(1, std::thread::hardware_concurrency()));
    const size_t chunk = (all_deps.size() + nthreads - 1) / nthreads;
    std::vector<std::thread> workers;
    workers.reserve(nthreads);
    for (size_t t = 0; t < nthreads; ++t) {
      size_t b = t * chunk;
      if (b >= all_deps.size()) break;
      size_t e = std::min(all_deps.size(), b + chunk);
      workers.emplace_back(checkRange, b, e, std::ref(found), std::ref(rmu), std::ref(st.reason));
    }
    for (auto& w : workers) w.join();
  } else {
    checkRange(0, all_deps.size(), found, rmu, st.reason);
  }

  if (!found.load(std::memory_order_acquire)) {
    struct stat sb {};
    for (const auto& oo : plan.order_only) {
      if (fstatat(dirfd, oo.c_str(), &sb, 0) != 0) {
        st.stale = true;
        st.reason = "missing order-only: " + oo;
        close(dirfd);
        return done();
      }
    }
  } else {
    st.stale = true;
  }

  close(dirfd);
  return done();
}

bool isExecutableLinkRuleName(std::string_view rule) {
  if (rule.find("solink") != std::string_view::npos ||
      rule.find("alink") != std::string_view::npos ||
      rule.find("SHARED_LIBRARY") != std::string_view::npos ||
      rule.find("MODULE_LIBRARY") != std::string_view::npos ||
      rule.find("STATIC_LIBRARY") != std::string_view::npos) {
    return false;
  }
  return rule == "link" || rule.ends_with("_link") || rule.ends_with("_rust_bin") ||
         rule.find("EXECUTABLE_LINKER") != std::string_view::npos ||
         rule.find("LINKER") != std::string_view::npos;
}

bool endsWithOddDollar(std::string_view s) {
  size_t td = 0;
  for (size_t k = s.size(); k > 0 && s[k - 1] == '$'; --k) ++td;
  return (td % 2) == 1;
}

bool ninjaTokenHasVarRef(std::string_view tok) {
  for (size_t i = 0; i < tok.size(); ++i) {
    if (tok[i] != '$') continue;
    if (i + 1 >= tok.size()) return true;
    char next = tok[i + 1];
    if (next == ' ' || next == ':' || next == '$') {
      ++i;
      continue;
    }
    return true;
  }
  return false;
}

std::string normalizeNinjaRelPath(std::string_view p) {
  std::string stripped = stripDotSlash(p);
  if (stripped.empty()) return {};
  std::string norm = fs::path(stripped).lexically_normal().generic_string();
  return stripDotSlash(norm);
}

std::unordered_set<std::string> collectExistingExecBasenames(const fs::path& abs_out) {
  std::unordered_set<std::string> names;
  constexpr fs::perms kExecMask =
      fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec;
  std::error_code ec;
  fs::directory_iterator it(abs_out, fs::directory_options::skip_permission_denied, ec);
  if (ec) return names;
  for (const auto& entry : it) {
    std::error_code e2;
    std::string fname = entry.path().filename().string();
    if (fname.empty()) continue;
    auto st = entry.status(e2);
    if (e2) continue;
    if (fs::is_regular_file(st) && (st.permissions() & kExecMask) != fs::perms::none) {
      names.insert(std::move(fname));
    } else if (fs::is_directory(st) && fname[0] != '.' && fname != "obj" && fname != "gen" &&
               (fs::is_regular_file(entry.path() / "toolchain.ninja", e2) ||
                fname.starts_with("clang") || fname.find("host") != std::string::npos ||
                fname.find("tools") != std::string::npos || fname == "bin")) {
      std::error_code e3;
      fs::directory_iterator sub_it(entry.path(), fs::directory_options::skip_permission_denied, e3);
      if (e3) continue;
      for (const auto& sub : sub_it) {
        std::error_code e4;
        auto sst = sub.status(e4);
        if (e4) continue;
        if (fs::is_regular_file(sst) && (sst.permissions() & kExecMask) != fs::perms::none) {
          std::string sname = sub.path().filename().string();
          if (!sname.empty()) names.insert(std::move(sname));
        }
      }
    }
  }
  return names;
}

bool ninjaSubninjaMatchesExec(std::string_view rel_path,
                              const std::unordered_set<std::string>& exec_basenames) {
  size_t slash = rel_path.rfind('/');
  std::string_view base = (slash == std::string_view::npos) ? rel_path : rel_path.substr(slash + 1);
  if (!base.ends_with(".ninja")) return false;
  std::string_view stem = base.substr(0, base.size() - 6);
  if (stem.empty()) return false;
  return exec_basenames.contains(std::string(stem));
}

bool parseExecutableLinkOutputs(std::string_view logical_line,
                                std::vector<std::string>& out_paths) {
  out_paths.clear();
  if (!logical_line.starts_with("build ")) return false;
  size_t colon = findUnescapedColon(logical_line, 6);
  if (colon == std::string_view::npos) return false;
  std::string_view lhs = logical_line.substr(6, colon - 6);
  std::string_view rhs = logical_line.substr(colon + 1);
  while (!rhs.empty() && (rhs.front() == ' ' || rhs.front() == '\t')) rhs.remove_prefix(1);
  size_t rule_end = 0;
  while (rule_end < rhs.size() && rhs[rule_end] != ' ' && rhs[rule_end] != '\t') ++rule_end;
  std::string_view rule = rhs.substr(0, rule_end);
  if (!isExecutableLinkRuleName(rule)) return false;

  auto lhs_toks = splitNinjaRawTokens(lhs);
  for (const auto& rt : lhs_toks) {
    if (rt == "||" || rt == "|@") break;
    if (rt == "|") continue;
    if (ninjaTokenHasVarRef(rt)) return false;
    std::string u = normalizeNinjaRelPath(unescapeNinjaToken(rt));
    if (u.empty()) return false;
    out_paths.push_back(std::move(u));
  }
  return !out_paths.empty();
}

struct ShadowFileStamp {
  std::string rel_path;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = -1;
};

bool statRelFileStamp(const fs::path& abs_out, const std::string& rel_path, ShadowFileStamp& out) {
  struct stat st {};
  std::string full = (abs_out / rel_path).string();
  if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  out.rel_path = rel_path;
  out.mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
  out.mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
  out.size = static_cast<int64_t>(st.st_size);
  return true;
}

struct ShadowNinjaResult {
  bool rewrote_root = false;
  std::vector<std::string> skipped_names;
  std::vector<std::string> exec_basenames;
  std::vector<std::string> touched_files;
  double elapsed_ms = 0.0;
};

// Rewrites `build.ninja` (and only affected level-1 toolchain files plus basename-matched
// leaf subninjas) into `abs_out / tmp_rel_name`, commenting out executable link edges whose
// outputs already exist on disk and are not any requested target.
Result<ShadowNinjaResult> shadowNinjaWithoutHostGenerators(
    const fs::path& abs_out,
    const std::string& tmp_rel_name,
    const std::vector<std::string>& target_outputs) {
  const auto t0 = std::chrono::steady_clock::now();
  ShadowNinjaResult result;
  const fs::path tmp_dir = abs_out / tmp_rel_name;
  std::unordered_set<std::string> canonical_targets;
  for (const auto& to : target_outputs) {
    std::string norm = normalizeNinjaRelPath(to);
    if (!norm.empty()) canonical_targets.insert(std::move(norm));
  }
  const auto exec_basenames = collectExistingExecBasenames(abs_out);
  result.exec_basenames.assign(exec_basenames.begin(), exec_basenames.end());
  std::sort(result.exec_basenames.begin(), result.exec_basenames.end());
  if (exec_basenames.empty()) {
    result.touched_files.push_back("build.ninja");
    result.elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return result;
  }

  std::unordered_map<std::string, bool> visited_rewritten;
  std::unordered_set<std::string> visiting;
  std::unordered_set<std::string> skipped_set;
  std::unordered_set<std::string> touched_set;
  std::string shadow_err;

  auto assembleLogicalLine = [](const std::string& content,
                                size_t line_start,
                                size_t line_end,
                                size_t next_pos,
                                std::string& buf) {
    std::string_view first(content.data() + line_start, line_end - line_start);
    if (!first.empty() && first.back() == '\r') first.remove_suffix(1);
    buf.assign(first.data(), first.size() - 1);
    size_t p = next_pos;
    const size_t sz = content.size();
    while (p < sz) {
      size_t nl = content.find('\n', p);
      size_t e = (nl == std::string::npos) ? sz : nl;
      size_t np = (nl == std::string::npos) ? sz : (nl + 1);
      std::string_view ln(content.data() + p, e - p);
      if (!ln.empty() && ln.back() == '\r') ln.remove_suffix(1);
      size_t k = 0;
      while (k < ln.size() && (ln[k] == ' ' || ln[k] == '\t')) ++k;
      buf.append(ln.data() + k, ln.size() - k);
      if (!endsWithOddDollar(buf)) break;
      buf.pop_back();
      p = np;
    }
  };

  std::function<bool(const std::string&, int)> shadowFile =
      [&](const std::string& rel_path, int depth) -> bool {
    if (!shadow_err.empty()) return false;
    std::string norm_rel = normalizeNinjaRelPath(rel_path);
    if (norm_rel.empty()) return false;
    if (auto it = visited_rewritten.find(norm_rel); it != visited_rewritten.end()) {
      return it->second;
    }
    if (visiting.contains(norm_rel)) return false;

    fs::path src_path = abs_out / norm_rel;
    std::string content;
    if (!readFileToString(src_path, content)) {
      visited_rewritten[norm_rel] = false;
      return false;
    }
    if (touched_set.insert(norm_rel).second) {
      result.touched_files.push_back(norm_rel);
    }

    visiting.insert(norm_rel);
    bool modified = false;
    bool in_skipped_build = false;
    bool continuing_skipped = false;
    bool continuing_normal = false;
    std::string out;
    std::string logical_buf;
    std::vector<std::string> link_outs;

    auto ensureOut = [&](size_t upto) {
      if (!modified) {
        modified = true;
        out.reserve(content.size() + 1024);
        out.append(content.data(), upto);
      }
    };

    size_t pos = 0;
    const size_t sz = content.size();
    while (pos < sz) {
      size_t line_start = pos;
      size_t nl = content.find('\n', pos);
      size_t line_end = (nl == std::string::npos) ? sz : nl;
      size_t next_pos = (nl == std::string::npos) ? sz : (nl + 1);
      pos = next_pos;

      std::string_view raw_line(content.data() + line_start, next_pos - line_start);
      std::string_view line(content.data() + line_start, line_end - line_start);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      const bool odd_dollar = endsWithOddDollar(line);

      if (continuing_skipped) {
        ensureOut(line_start);
        out.append("# ");
        out.append(raw_line);
        continuing_skipped = odd_dollar;
        continue;
      }

      if (in_skipped_build) {
        if (!line.empty() && (line[0] == ' ' || line[0] == '\t')) {
          ensureOut(line_start);
          out.append("# ");
          out.append(raw_line);
          continuing_skipped = odd_dollar;
          continue;
        }
        in_skipped_build = false;
      }

      if (continuing_normal) {
        if (modified) out.append(raw_line);
        continuing_normal = odd_dollar;
        continue;
      }

      if (!line.empty()) {
        char c0 = line[0];
        if ((c0 == 's' && line.starts_with("subninja ")) ||
            (c0 == 'i' && line.starts_with("include "))) {
          size_t kw_len = (c0 == 's') ? 9 : 8;
          size_t tok_start = kw_len;
          while (tok_start < line.size() && (line[tok_start] == ' ' || line[tok_start] == '\t')) {
            ++tok_start;
          }
          size_t tok_end = line.size();
          while (tok_end > tok_start && (line[tok_end - 1] == ' ' || line[tok_end - 1] == '\t')) {
            --tok_end;
          }
          std::string_view raw_tok = line.substr(tok_start, tok_end - tok_start);
          if (!raw_tok.empty() && !odd_dollar && !ninjaTokenHasVarRef(raw_tok)) {
            std::string sub_rel = normalizeNinjaRelPath(unescapeNinjaToken(raw_tok));
            bool matches_exec = ninjaSubninjaMatchesExec(sub_rel, exec_basenames);
            if ((depth == 0) || (depth == 1 && matches_exec)) {
              if (shadowFile(sub_rel, depth + 1)) {
                ensureOut(line_start);
                std::string_view prefix(content.data() + line_start, tok_start);
                while (raw_tok.starts_with("./")) raw_tok.remove_prefix(2);
                std::string_view suffix(content.data() + line_start + tok_end,
                                        (next_pos - line_start) - tok_end);
                out.append(prefix);
                out.append(tmp_rel_name);
                out.push_back('/');
                out.append(raw_tok);
                out.append(suffix);
                continuing_normal = false;
                continue;
              }
              if (!shadow_err.empty()) {
                visiting.erase(norm_rel);
                return false;
              }
            }
          }
        } else if (c0 == 'b' && line.starts_with("build ")) {
          std::string_view inspect_line = line;
          bool check_outputs = false;
          size_t colon = findUnescapedColon(line, 6);
          if (colon != std::string_view::npos) {
            std::string_view rhs = line.substr(colon + 1);
            while (!rhs.empty() && (rhs.front() == ' ' || rhs.front() == '\t')) {
              rhs.remove_prefix(1);
            }
            size_t rule_end = 0;
            while (rule_end < rhs.size() && rhs[rule_end] != ' ' && rhs[rule_end] != '\t') {
              ++rule_end;
            }
            check_outputs = isExecutableLinkRuleName(rhs.substr(0, rule_end));
          } else if (odd_dollar) {
            assembleLogicalLine(content, line_start, line_end, next_pos, logical_buf);
            inspect_line = logical_buf;
            check_outputs = true;
          }

          if (check_outputs && parseExecutableLinkOutputs(inspect_line, link_outs)) {
            bool is_requested_target = false;
            bool all_exist = true;
            for (const auto& lo : link_outs) {
              if (canonical_targets.contains(lo)) {
                is_requested_target = true;
                break;
              }
              struct stat st {};
              std::string full_out = (abs_out / lo).string();
              if (::stat(full_out.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                all_exist = false;
                break;
              }
            }
            if (!is_requested_target && all_exist) {
              ensureOut(line_start);
              out.append("# ");
              out.append(raw_line);
              in_skipped_build = true;
              continuing_skipped = odd_dollar;
              const std::string& primary = link_outs.front();
              if (skipped_set.insert(primary).second) {
                result.skipped_names.push_back(primary);
              }
              continue;
            }
          }
        }
      }

      if (modified) out.append(raw_line);
      continuing_normal = odd_dollar;
    }

    if (modified) {
      std::error_code ec;
      if (!fs::exists(tmp_dir, ec)) {
        fs::create_directories(tmp_dir, ec);
        if (ec) {
          shadow_err = "failed to create shadow directory '" + tmp_dir.string() +
                       "': " + ec.message();
          visiting.erase(norm_rel);
          return false;
        }
        ::chmod(tmp_dir.c_str(), 0700);
      }
      fs::path shadow_path = tmp_dir / norm_rel;
      if (shadow_path.has_parent_path()) {
        fs::create_directories(shadow_path.parent_path(), ec);
        if (ec) {
          shadow_err = "failed to create shadow parent directory '" +
                       shadow_path.parent_path().string() + "': " + ec.message();
          visiting.erase(norm_rel);
          return false;
        }
      }
      if (!writeStringToFile(shadow_path, out)) {
        shadow_err = "failed to write shadow ninja file '" + shadow_path.string() + "'";
        visiting.erase(norm_rel);
        return false;
      }
    }

    visiting.erase(norm_rel);
    visited_rewritten[norm_rel] = modified;
    return modified;
  };

  result.rewrote_root = shadowFile("build.ninja", 0);
  if (!shadow_err.empty()) {
    return Error::make(ErrorCode::IOError, shadow_err);
  }
  std::sort(result.skipped_names.begin(), result.skipped_names.end());
  std::sort(result.touched_files.begin(), result.touched_files.end());
  result.elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return result;
}

struct NoLinkCacheMeta {
  std::string link_output;
  std::string link_rule;
  std::string source_ninja;
  uint64_t explicit_count = 0;
  uint64_t implicit_count = 0;
  uint64_t solibs_count = 0;
  uint64_t order_only_count = 0;
  bool rewrote_root = false;
  std::vector<std::string> target_outputs;
  std::vector<std::string> skipped_names;
};

bool tryLoadNoLinkCache(const fs::path& abs_out,
                        const fs::path& cache_entry_dir,
                        const std::vector<std::string>& sorted_targets,
                        bool include_order_only,
                        bool skip_host_generators,
                        NoLinkCacheMeta& out_meta) {
  std::string raw;
  if (!readFileToString(cache_entry_dir / "meta.json", raw)) return false;
  auto parsed = json::parse(raw);
  if (!parsed.ok() || !parsed.value().isObject()) return false;
  const auto& obj = parsed.value();

  auto getInt = [&](const char* k, int64_t def = -1) -> int64_t {
    const auto* v = obj.get(k);
    return v ? v->asInt(def) : def;
  };
  auto getBool = [&](const char* k, bool def = false) -> bool {
    const auto* v = obj.get(k);
    return (v && v->isBool()) ? v->asBool() : def;
  };
  auto getStr = [&](const char* k) -> std::string {
    const auto* v = obj.get(k);
    return (v && v->isString()) ? v->asString() : "";
  };

  if (getInt("version") != 2) return false;
  const auto* t_v = obj.get("targets");
  if (!t_v || !t_v->isArray()) return false;
  std::vector<std::string> cached_targets;
  cached_targets.reserve(t_v->asArray().size());
  for (const auto& tv : t_v->asArray()) {
    if (!tv.isString()) return false;
    cached_targets.push_back(tv.asString());
  }
  if (cached_targets != sorted_targets) return false;
  if (getBool("include_order_only") != include_order_only) return false;
  if (getBool("skip_host_generators") != skip_host_generators) return false;

  std::error_code ec;
  if (!fs::is_regular_file(cache_entry_dir / "wrapper.ninja", ec)) return false;
  bool rewrote_root = getBool("rewrote_root");
  if (rewrote_root && !fs::is_regular_file(cache_entry_dir / "shadow/build.ninja", ec)) {
    return false;
  }

  const auto* files_v = obj.get("files");
  if (!files_v || !files_v->isArray() || files_v->asArray().empty()) return false;
  for (const auto& fv : files_v->asArray()) {
    if (!fv.isObject()) return false;
    const auto* rp = fv.get("rel_path");
    const auto* ms = fv.get("mtime_sec");
    const auto* mn = fv.get("mtime_nsec");
    const auto* sz = fv.get("size");
    if (!rp || !rp->isString() || !ms || !mn || !sz) return false;
    ShadowFileStamp cur;
    if (!statRelFileStamp(abs_out, rp->asString(), cur)) return false;
    if (cur.mtime_sec != ms->asInt() || cur.mtime_nsec != mn->asInt() || cur.size != sz->asInt()) {
      return false;
    }
  }

  std::vector<std::string> skipped;
  if (const auto* sk = obj.get("skipped_names"); sk && sk->isArray()) {
    for (const auto& sv : sk->asArray()) {
      if (!sv.isString()) return false;
      skipped.push_back(sv.asString());
    }
  }

  std::vector<std::string> cached_outputs;
  if (const auto* to_v = obj.get("target_outputs"); to_v && to_v->isArray()) {
    for (const auto& tv : to_v->asArray()) {
      if (!tv.isString()) return false;
      cached_outputs.push_back(tv.asString());
    }
  }
  if (cached_outputs.size() != sorted_targets.size()) return false;

  if (skip_host_generators) {
    for (const auto& srel : skipped) {
      struct stat st {};
      std::string full = (abs_out / srel).string();
      if (::stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
    }
    const auto* eb_v = obj.get("exec_basenames");
    if (!eb_v || !eb_v->isArray()) return false;
    std::vector<std::string> cached_eb;
    cached_eb.reserve(eb_v->asArray().size());
    for (const auto& ev : eb_v->asArray()) {
      if (!ev.isString()) return false;
      cached_eb.push_back(ev.asString());
    }
    auto cur_eb_set = collectExistingExecBasenames(abs_out);
    std::vector<std::string> cur_eb(cur_eb_set.begin(), cur_eb_set.end());
    std::sort(cur_eb.begin(), cur_eb.end());
    if (cur_eb != cached_eb) return false;
  }

  out_meta.link_output = getStr("link_output");
  out_meta.link_rule = getStr("link_rule");
  out_meta.source_ninja = getStr("source_ninja");
  out_meta.explicit_count = obj.get("explicit_inputs") ? obj.get("explicit_inputs")->asUint() : 0;
  out_meta.implicit_count = obj.get("implicit_inputs") ? obj.get("implicit_inputs")->asUint() : 0;
  out_meta.solibs_count = obj.get("solibs") ? obj.get("solibs")->asUint() : 0;
  out_meta.order_only_count =
      obj.get("order_only_inputs") ? obj.get("order_only_inputs")->asUint() : 0;
  out_meta.rewrote_root = rewrote_root;
  out_meta.target_outputs = std::move(cached_outputs);
  out_meta.skipped_names = std::move(skipped);
  return true;
}

bool writeNoLinkCacheMeta(const fs::path& cache_entry_dir,
                          const std::vector<std::string>& sorted_targets,
                          bool include_order_only,
                          bool skip_host_generators,
                          const NoLinkCacheMeta& meta,
                          const std::vector<std::string>& exec_basenames,
                          const std::vector<ShadowFileStamp>& stamps) {
  json::Value o = json::Value::object();
  o["version"] = 2;
  json::Value::Array tg;
  tg.reserve(sorted_targets.size());
  for (const auto& t : sorted_targets) tg.emplace_back(t);
  o["targets"] = std::move(tg);
  o["include_order_only"] = include_order_only;
  o["skip_host_generators"] = skip_host_generators;
  o["link_output"] = meta.link_output;
  o["link_rule"] = meta.link_rule;
  o["source_ninja"] = meta.source_ninja;
  o["explicit_inputs"] = meta.explicit_count;
  o["implicit_inputs"] = meta.implicit_count;
  o["solibs"] = meta.solibs_count;
  o["order_only_inputs"] = meta.order_only_count;
  o["rewrote_root"] = meta.rewrote_root;

  json::Value::Array to_arr;
  to_arr.reserve(meta.target_outputs.size());
  for (const auto& s : meta.target_outputs) to_arr.emplace_back(s);
  o["target_outputs"] = std::move(to_arr);

  json::Value::Array sk;
  sk.reserve(meta.skipped_names.size());
  for (const auto& s : meta.skipped_names) sk.emplace_back(s);
  o["skipped_names"] = std::move(sk);

  json::Value::Array eb;
  eb.reserve(exec_basenames.size());
  for (const auto& s : exec_basenames) eb.emplace_back(s);
  o["exec_basenames"] = std::move(eb);

  json::Value::Array fl;
  fl.reserve(stamps.size());
  for (const auto& st : stamps) {
    json::Value fo = json::Value::object();
    fo["rel_path"] = st.rel_path;
    fo["mtime_sec"] = st.mtime_sec;
    fo["mtime_nsec"] = st.mtime_nsec;
    fo["size"] = st.size;
    fl.emplace_back(std::move(fo));
  }
  o["files"] = std::move(fl);

  fs::path tmp_meta = cache_entry_dir / ("meta.json.tmp." + std::to_string(getpid()));
  if (!writeStringToFile(tmp_meta, json::dump(o, 2))) return false;
  std::error_code ec;
  fs::rename(tmp_meta, cache_entry_dir / "meta.json", ec);
  if (ec) {
    fs::remove(tmp_meta, ec);
    return false;
  }
  return true;
}

struct OverlayBaseSnapshot {
  fs::path overlay_path;
  fs::path base_path;
  bool base_existed = false;
  int64_t mtime_sec = 0;
  int64_t mtime_nsec = 0;
  int64_t size = -1;
  uint64_t ino = 0;
};

std::vector<OverlayBaseSnapshot> snapshotOverlayBaseStates(const fs::path& abs_out,
                                                           const fs::path& abs_overlay) {
  std::vector<OverlayBaseSnapshot> snaps;
  std::error_code ec;
  if (!fs::is_directory(abs_overlay, ec)) return snaps;
  for (auto it = fs::recursive_directory_iterator(
           abs_overlay, fs::directory_options::skip_permission_denied, ec);
       it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) break;
    std::error_code e2;
    if (!it->is_regular_file(e2)) continue;
    fs::path rel = fs::relative(it->path(), abs_overlay, e2);
    if (e2 || rel.empty()) continue;
    std::string fname = rel.filename().string();
    if (fname.empty() || fname[0] == '.') continue;
    if (rel.extension() != ".o") continue;

    OverlayBaseSnapshot snap;
    snap.overlay_path = it->path();
    snap.base_path = abs_out / rel;
    struct stat st {};
    if (::stat(snap.base_path.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      snap.base_existed = true;
      snap.mtime_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
      snap.mtime_nsec = static_cast<int64_t>(st.st_mtim.tv_nsec);
      snap.size = static_cast<int64_t>(st.st_size);
      snap.ino = static_cast<uint64_t>(st.st_ino);
    }
    snaps.push_back(std::move(snap));
  }
  return snaps;
}

uint64_t pruneRebuiltOverlayFiles(const std::vector<OverlayBaseSnapshot>& snaps) {
  uint64_t pruned = 0;
  for (const auto& s : snaps) {
    struct stat st {};
    if (::stat(s.base_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    const bool changed =
        !s.base_existed ||
        static_cast<int64_t>(st.st_mtim.tv_sec) != s.mtime_sec ||
        static_cast<int64_t>(st.st_mtim.tv_nsec) != s.mtime_nsec ||
        static_cast<int64_t>(st.st_size) != s.size ||
        static_cast<uint64_t>(st.st_ino) != s.ino;
    if (changed) {
      std::error_code ec;
      if (fs::remove(s.overlay_path, ec)) ++pruned;
    }
  }
  return pruned;
}

std::string resolveIntrospectNinjaTool(const fs::path& abs_out) {
  if (const char* env_ln = std::getenv("LLVMVM_NINJA"); env_ln && *env_ln) {
    return env_ln;
  }
  if (const char* env_ninja = std::getenv("NINJA"); env_ninja && *env_ninja) {
    return env_ninja;
  }
  std::error_code ec;
  fs::path sibling_ninja = fs::weakly_canonical(abs_out / "../../third_party/ninja/ninja", ec);
  if (!ec && ::access(sibling_ninja.c_str(), X_OK) == 0) {
    return sibling_ninja.string();
  }
  if (auto nj = findExecutableOnPath("ninja")) return *nj;
  return resolveNinjaTool();
}

std::unordered_set<std::string> loadWarmsetObjPaths(
    const std::vector<std::string>& warmset_files,
    const std::vector<std::string>& warmset_dirs) {
  std::unordered_set<std::string> objs;
  std::vector<std::string> all_files = warmset_files;
  std::error_code ec;
  for (const auto& dir : warmset_dirs) {
    if (!fs::is_directory(dir, ec)) continue;
    std::vector<std::string> found;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      if (ec) break;
      std::error_code fec;
      if (!entry.is_regular_file(fec)) continue;
      std::string fn = entry.path().filename().string();
      if (!fn.empty() && fn[0] != '.' && fn.ends_with(".warmset")) {
        found.push_back(entry.path().string());
      }
    }
    std::sort(found.begin(), found.end());
    all_files.insert(all_files.end(), found.begin(), found.end());
  }

  for (const auto& wf : all_files) {
    std::ifstream in(wf, std::ios::binary);
    if (!in) continue;
    bool saw_header = false;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      if (!saw_header) {
        if (line != "LLVMWS01") break;
        saw_header = true;
        continue;
      }
      if (line.size() <= 2 || !line.starts_with("M ")) continue;
      std::string_view id = std::string_view(line).substr(2);
      if (size_t hash = id.rfind('#'); hash != std::string_view::npos) {
        bool all_digits = (hash + 1 < id.size());
        for (size_t k = hash + 1; k < id.size() && all_digits; ++k) {
          all_digits = std::isdigit(static_cast<unsigned char>(id[k])) != 0;
        }
        if (all_digits) id = id.substr(0, hash);
      }
      size_t lp = id.find('(');
      size_t rp = (lp != std::string_view::npos) ? id.rfind(')') : std::string_view::npos;
      if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp + 1) {
        std::string mem = normalizeNinjaRelPath(id.substr(lp + 1, rp - lp - 1));
        if (!mem.empty()) objs.insert(std::move(mem));
        std::string arch = normalizeNinjaRelPath(id.substr(0, lp));
        if (!arch.empty()) objs.insert(std::move(arch));
      } else {
        std::string norm = normalizeNinjaRelPath(id);
        if (!norm.empty()) objs.insert(std::move(norm));
      }
    }
  }
  return objs;
}

std::vector<std::string> parseExplainDirtyOutputs(std::string_view output) {
  std::vector<std::string> dirty;
  std::unordered_set<std::string> seen;
  auto pushPath = [&](std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\'')) {
      raw.remove_prefix(1);
    }
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\'' ||
                            raw.back() == '\r')) {
      raw.remove_suffix(1);
    }
    std::string norm = normalizeNinjaRelPath(raw);
    if (!norm.empty() && seen.insert(norm).second) dirty.push_back(std::move(norm));
  };
  auto findEarliest = [](std::string_view s, std::initializer_list<std::string_view> needles) {
    size_t best = std::string_view::npos;
    for (auto n : needles) {
      size_t k = s.find(n);
      if (k != std::string_view::npos && (best == std::string_view::npos || k < best)) {
        best = k;
      }
    }
    return best;
  };

  size_t pos = 0;
  while (pos < output.size()) {
    size_t nl = output.find('\n', pos);
    size_t end = (nl == std::string_view::npos) ? output.size() : nl;
    std::string_view line = output.substr(pos, end - pos);
    pos = (nl == std::string_view::npos) ? output.size() : (nl + 1);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

    constexpr std::string_view kPrefix = "ninja explain: ";
    std::string_view msg = line.starts_with(kPrefix) ? line.substr(kPrefix.size()) : line;
    if (msg.empty()) continue;

    if (msg.starts_with("output ")) {
      std::string_view rest = msg.substr(7);
      size_t k = findEarliest(
          rest, {" doesn't exist", " older than most recent input ", " flush error"});
      if (k != std::string_view::npos) pushPath(rest.substr(0, k));
    } else if (msg.starts_with("restat of output ")) {
      std::string_view rest = msg.substr(17);
      if (size_t k = rest.find(" older than most recent input ");
          k != std::string_view::npos) {
        pushPath(rest.substr(0, k));
      }
    } else if (msg.starts_with("command line changed for ")) {
      pushPath(msg.substr(25));
    } else if (msg.starts_with("command line not found in log for ")) {
      pushPath(msg.substr(34));
    } else if (msg.starts_with("edge changed for ")) {
      pushPath(msg.substr(17));
    } else if (msg.starts_with("toggle sandbox on for ")) {
      pushPath(msg.substr(22));
    } else if (msg.starts_with("toggle sandbox off for ")) {
      pushPath(msg.substr(23));
    } else if (msg.starts_with("deps for '")) {
      std::string_view rest = msg.substr(10);
      if (size_t k = rest.find("' are missing"); k != std::string_view::npos) {
        pushPath(rest.substr(0, k));
      }
    } else if (msg.starts_with("deps for ")) {
      std::string_view rest = msg.substr(9);
      size_t k = findEarliest(
          rest, {" dirty: ", " missing-deps: ", " stale-deps: ", " missing-inputs: ",
                 " are missing"});
      if (k != std::string_view::npos) pushPath(rest.substr(0, k));
    } else if (msg.ends_with(" is dirty")) {
      pushPath(msg.substr(0, msg.size() - 9));
    }
  }
  return dirty;
}

std::vector<std::string> collectArchivePathsFromWrapper(const fs::path& wrapper_path) {
  std::vector<std::string> archives;
  std::vector<std::string> lines;
  if (!readNinjaLogicalLines(wrapper_path, lines)) return archives;
  std::unordered_set<std::string> seen;
  for (const auto& line : lines) {
    if (!line.starts_with("build ")) continue;
    size_t ph = line.find(": phony ");
    if (ph == std::string::npos) continue;
    auto toks = splitNinjaRawTokens(std::string_view(line).substr(ph + 8));
    for (const auto& rt : toks) {
      if (rt == "|" || rt == "||" || rt == "|@") continue;
      std::string u = normalizeNinjaRelPath(unescapeNinjaToken(rt));
      if (u.ends_with(".a") && seen.insert(u).second) archives.push_back(std::move(u));
    }
  }
  return archives;
}

struct Phase1FileSnap {
  std::string rel_path;
  uint64_t size = 0;
  uint64_t hash = 0;
  struct timespec atim {};
  struct timespec mtim {};
};

bool snapshotPhase1File(const fs::path& full_path,
                        const std::string& rel_path,
                        Phase1FileSnap& out) {
  struct stat st {};
  if (::stat(full_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  constexpr off_t kMaxHashBytes = 64LL * 1024 * 1024;
  if (st.st_size < 0 || st.st_size > kMaxHashBytes) return false;
  std::ifstream in(full_path, std::ios::binary);
  if (!in) return false;
  uint64_t h = 14695981039346656037ULL;
  char buf[65536];
  uint64_t total = 0;
  while (in) {
    in.read(buf, sizeof(buf));
    std::streamsize n = in.gcount();
    if (n <= 0) break;
    total += static_cast<uint64_t>(n);
    for (std::streamsize i = 0; i < n; ++i) {
      h ^= static_cast<unsigned char>(buf[i]);
      h *= 1099511628211ULL;
    }
  }
  if (in.bad()) return false;
  out.rel_path = rel_path;
  out.size = total;
  out.hash = h;
  out.atim = st.st_atim;
  out.mtim = st.st_mtim;
  return true;
}

bool isObjectPath(std::string_view p) {
  return p.ends_with(".o") || p.ends_with(".obj");
}

bool isSourceCodePath(std::string_view p) {
  return p.ends_with(".cc") || p.ends_with(".cpp") || p.ends_with(".cxx") || p.ends_with(".c");
}

bool isPhase1CodegenOutput(std::string_view p,
                           const std::unordered_set<std::string>& excluded_outputs) {
  if (p.empty() || p.starts_with("__llvmvm_nolink_") || p.starts_with("phony/")) return false;
  if (excluded_outputs.contains(std::string(p))) return false;
  if (isObjectPath(p) || p.ends_with(".a") || p.ends_with(".rlib") || p.ends_with(".so") ||
      p.ends_with(".so.TOC") || p.ends_with(".dylib") || p.ends_with(".stamp")) {
    return false;
  }
  // Skip bare phony/target names that carry neither a directory separator nor an extension.
  return p.find('/') != std::string_view::npos || p.find('.') != std::string_view::npos;
}

bool isThinArchiveFile(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  char magic[8] = {};
  in.read(magic, sizeof(magic));
  return in.gcount() == 8 && std::string_view(magic, 8) == "!<thin>\n";
}

// Queries Ninja for each target's first explicit input (`rel_obj -> source_file`).
std::unordered_map<std::string, std::vector<std::string>> queryNinjaExplicitInputs(
    const fs::path& abs_out,
    const std::string& wrapper_name,
    const std::string& ninja_tool,
    const std::vector<std::string>& query_targets) {
  std::unordered_map<std::string, std::vector<std::string>> result;
  constexpr size_t kChunk = 1024;
  for (size_t i = 0; i < query_targets.size(); i += kChunk) {
    std::string cmd = shellQuote(ninja_tool) + " -C " + shellQuote(abs_out.string()) +
                      " -f " + shellQuote(wrapper_name) + " -t query";
    size_t end = std::min(query_targets.size(), i + kChunk);
    for (size_t k = i; k < end; ++k) {
      cmd.push_back(' ');
      cmd.append(shellQuote(query_targets[k]));
    }
    std::string out;
    if (runShellCommandInDir("", cmd, out) != 0) continue;

    std::string cur_target;
    bool in_input = false;
    size_t pos = 0;
    while (pos < out.size()) {
      size_t nl = out.find('\n', pos);
      size_t e = (nl == std::string::npos) ? out.size() : nl;
      std::string_view line(out.data() + pos, e - pos);
      pos = (nl == std::string::npos) ? out.size() : (nl + 1);
      if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
      if (line.empty()) continue;

      if (line[0] != ' ' && line[0] != '\t' && line.back() == ':') {
        cur_target = normalizeNinjaRelPath(line.substr(0, line.size() - 1));
        in_input = false;
        continue;
      }
      if (cur_target.empty()) continue;
      std::string t = trim(line);
      if (t.starts_with("input:")) {
        in_input = true;
        continue;
      }
      if (t == "outputs:") {
        in_input = false;
        continue;
      }
      if (in_input) {
        if (t == "|" || t == "||" || t == "|@") {
          in_input = false;
          continue;
        }
        std::string_view tv(t);
        if (tv.starts_with("| ") || tv.starts_with("|| ") || tv.starts_with("|@ ")) {
          in_input = false;
          continue;
        }
        result[cur_target].push_back(normalizeNinjaRelPath(t));
      }
    }
  }
  return result;
}

std::string escapeNinjaPath(std::string_view p) {
  std::string out;
  out.reserve(p.size());
  for (char c : p) {
    if (c == '$' || c == ' ' || c == ':') out.push_back('$');
    out.push_back(c);
  }
  return out;
}

size_t findUnescapedColon(std::string_view line) {
  for (size_t i = 0; i < line.size(); ++i) {
    if (line[i] == '$' && i + 1 < line.size()) {
      ++i;
      continue;
    }
    if (line[i] == ':') return i;
  }
  return std::string_view::npos;
}

void scanNinjaFileForExplicitInputs(
    const fs::path& ninja_path,
    const std::unordered_set<std::string>& wanted,
    std::unordered_map<std::string, std::vector<std::string>>& result,
    std::mutex* mu = nullptr) {
  std::vector<std::string> lines;
  if (!readNinjaLogicalLines(ninja_path, lines)) return;
  for (const auto& line : lines) {
    if (!line.starts_with("build ")) continue;
    size_t colon = findUnescapedColon(line);
    if (colon == std::string_view::npos || colon <= 6) continue;
    std::string_view lhs(line.data() + 6, colon - 6);
    auto lhs_toks = splitNinjaRawTokens(lhs);
    std::vector<std::string> matched_outs;
    for (const auto& rt : lhs_toks) {
      if (rt == "||" || rt == "|@") break;
      if (rt == "|") continue;
      if (ninjaTokenHasVarRef(rt)) continue;
      std::string u = normalizeNinjaRelPath(unescapeNinjaToken(rt));
      if (!u.empty() && wanted.contains(u)) matched_outs.push_back(std::move(u));
    }
    if (matched_outs.empty()) continue;

    std::string_view rhs(line.data() + colon + 1, line.size() - colon - 1);
    auto rhs_toks = splitNinjaRawTokens(rhs);
    if (rhs_toks.empty()) continue;
    std::vector<std::string> inps;
    bool has_var = false;
    for (size_t k = 1; k < rhs_toks.size(); ++k) {
      const auto& rt = rhs_toks[k];
      if (rt == "|" || rt == "||" || rt == "|@") break;
      if (ninjaTokenHasVarRef(rt)) {
        has_var = true;
        break;
      }
      std::string u = normalizeNinjaRelPath(unescapeNinjaToken(rt));
      if (!u.empty()) inps.push_back(std::move(u));
    }
    if (has_var || inps.empty()) continue;
    if (mu) {
      std::lock_guard<std::mutex> lk(*mu);
      for (const auto& o : matched_outs) result.try_emplace(o, inps);
    } else {
      for (const auto& o : matched_outs) result.try_emplace(o, inps);
    }
  }
}

bool isSafeRelativeSubpath(const fs::path& p) {
  if (p.empty() || p.is_absolute()) return false;
  for (const auto& part : p) {
    if (part == "..") return false;
  }
  return true;
}

// Fast direct subninja resolver for explicit build inputs (avoids loading the full Ninja graph
// via `ninja -t query`, falling back to `queryNinjaExplicitInputs` only for unresolved targets).
std::unordered_map<std::string, std::vector<std::string>> queryExplicitInputsFast(
    const fs::path& abs_out,
    const std::string& wrapper_name,
    const std::string& ninja_tool,
    const std::vector<std::string>& query_targets) {
  std::unordered_map<std::string, std::vector<std::string>> result;
  if (query_targets.empty()) return result;
  std::unordered_set<std::string> wanted(query_targets.begin(), query_targets.end());
  std::unordered_set<std::string> scanned_files;
  std::error_code ec;

  // Tier 1: Direct GN-layout `<dir>.ninja` walk-up + root `build.ninja`.
  std::vector<fs::path> tier1_files;
  auto addTier1 = [&](const fs::path& p) {
    std::string key = p.lexically_normal().string();
    if (scanned_files.insert(key).second && fs::is_regular_file(p, ec)) {
      tier1_files.push_back(p);
    }
  };
  addTier1(abs_out / "build.ninja");
  for (const auto& t : wanted) {
    fs::path dir = fs::path(t).parent_path();
    while (!dir.empty()) {
      std::string dstr = dir.generic_string();
      if (dstr.empty() || dstr == ".") break;
      addTier1(abs_out / (dstr + ".ninja"));
      fs::path parent = dir.parent_path();
      if (parent == dir) break;
      dir = std::move(parent);
    }
  }
  for (const auto& f : tier1_files) {
    scanNinjaFileForExplicitInputs(f, wanted, result);
  }

  std::unordered_set<std::string> remaining;
  for (const auto& t : wanted) {
    if (!result.contains(t)) remaining.insert(t);
  }

  // Tier 2: Parallel scan over remaining subninjas referenced from `build.ninja`.
  if (!remaining.empty()) {
    std::vector<fs::path> queue;
    std::unordered_set<std::string> visited_sub;
    auto enqueueSub = [&](const fs::path& p) {
      std::string key = p.lexically_normal().string();
      if (visited_sub.insert(key).second && fs::is_regular_file(p, ec)) {
        queue.push_back(p);
      }
    };
    enqueueSub(abs_out / "build.ninja");
    std::vector<fs::path> to_scan;
    for (size_t qi = 0; qi < queue.size(); ++qi) {
      fs::path cur = queue[qi];
      if (!scanned_files.contains(cur.lexically_normal().string())) {
        to_scan.push_back(cur);
      }
      std::ifstream in(cur);
      std::string line;
      while (std::getline(in, line)) {
        if (!line.starts_with("subninja ")) continue;
        std::string_view rest = trim(std::string_view(line).substr(9));
        if (rest.empty()) continue;
        std::string rel = normalizeNinjaRelPath(unescapeNinjaToken(rest));
        if (rel.empty() || rel.starts_with(".llvmvm_nolink_cache/")) continue;
        enqueueSub(abs_out / rel);
      }
    }

    if (!to_scan.empty()) {
      const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
      const size_t nthreads = std::min<size_t>({to_scan.size(), hw, size_t{16}});
      std::atomic<size_t> next_i{0};
      std::mutex mu;
      auto worker = [&]() {
        while (true) {
          size_t idx = next_i.fetch_add(1, std::memory_order_relaxed);
          if (idx >= to_scan.size()) break;
          scanNinjaFileForExplicitInputs(to_scan[idx], remaining, result, &mu);
        }
      };
      if (nthreads > 1) {
        std::vector<std::thread> threads;
        threads.reserve(nthreads);
        for (size_t t = 0; t < nthreads; ++t) threads.emplace_back(worker);
        for (auto& th : threads) th.join();
      } else {
        worker();
      }
    }
  }

  // Tier 3: Fall back to `ninja -t query` only for in-tree targets still unresolved.
  // Prebuilt external inputs (outside `abs_out`, e.g. `../...` or absolute paths) have no edge.
  std::vector<std::string> still_missing;
  for (const auto& t : remaining) {
    if (!result.contains(t) && isSafeRelativeSubpath(fs::path(t))) {
      still_missing.push_back(t);
    }
  }
  if (!still_missing.empty() && !ninja_tool.empty()) {
    std::sort(still_missing.begin(), still_missing.end());
    auto fb = queryNinjaExplicitInputs(abs_out, wrapper_name, ninja_tool, still_missing);
    for (auto& [k, v] : fb) result.try_emplace(k, std::move(v));
  }
  return result;
}

bool writeChunkedPhonyWrapper(const fs::path& dst,
                              const std::string& subninja_rel,
                              const std::string& phony_name,
                              const std::vector<std::string>& targets) {
  constexpr size_t kChunk = 256;
  std::string src;
  src.reserve(256 + targets.size() * 64);
  src.append("ninja_required_version = 1.7.2\nsubninja ")
      .append(escapeNinjaPath(subninja_rel))
      .push_back('\n');
  std::vector<std::string> chunks;
  for (size_t i = 0; i < targets.size(); i += kChunk) {
    std::string cn = phony_name + "_c" + std::to_string(i / kChunk);
    chunks.push_back(cn);
    src.append("build ").append(cn).append(": phony");
    size_t end = std::min(targets.size(), i + kChunk);
    for (size_t k = i; k < end; ++k) {
      src.push_back(' ');
      src.append(escapeNinjaPath(targets[k]));
    }
    src.push_back('\n');
  }
  src.append("build ").append(phony_name).append(": phony");
  for (const auto& c : chunks) src.append(" ").append(c);
  src.push_back('\n');
  return writeStringToFile(dst, src);
}

std::string buildNinjaInvocation(const std::string& build_cmd,
                                 const std::string& out_dir_str,
                                 const std::string& wrapper_name,
                                 const fs::path& wrapper_path,
                                 const std::string& phony_target,
                                 size_t jobs,
                                 bool dry_run,
                                 std::string& run_cwd_out) {
  run_cwd_out.clear();
  if (build_cmd.empty()) {
    const std::string tool = resolveNinjaTool();
    std::string cmd = shellQuote(tool) + " -C " + shellQuote(out_dir_str) +
                      " -f " + shellQuote(wrapper_name);
    if (jobs > 0) cmd += " -j " + std::to_string(jobs);
    if (dry_run) cmd += " -n";
    cmd += " " + shellQuote(phony_target);
    return cmd;
  }
  std::string cmd = build_cmd;
  const bool has_nf = (cmd.find("{ninja_file}") != std::string::npos ||
                       cmd.find("{ninja_path}") != std::string::npos);
  const bool has_t = (cmd.find("{targets}") != std::string::npos);
  cmd = replaceAll(cmd, "{out_dir}", shellQuote(out_dir_str));
  cmd = replaceAll(cmd, "{ninja_file}", shellQuote(wrapper_name));
  cmd = replaceAll(cmd, "{ninja_path}", shellQuote(wrapper_path.string()));
  cmd = replaceAll(cmd, "{targets}", shellQuote(phony_target));
  if (!has_nf && !has_t) {
    cmd += " -f " + shellQuote(wrapper_name);
    if (jobs > 0) cmd += " -j " + std::to_string(jobs);
    if (dry_run) cmd += " -n";
    cmd += " " + shellQuote(phony_target);
  }
  run_cwd_out = out_dir_str;
  return cmd;
}

bool writeDirtyObjsTsvAtomic(const fs::path& dst, std::string_view content) {
  std::error_code ec;
  if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
  fs::path tmp = dst.string() + ".tmp." + std::to_string(getpid());
  if (!writeStringToFile(tmp, content)) {
    fs::remove(tmp, ec);
    return false;
  }
  fs::rename(tmp, dst, ec);
  if (ec) {
    fs::remove(tmp, ec);
    return false;
  }
  return true;
}

bool loadNonThinArchivesCache(
    const fs::path& cache_file,
    std::unordered_map<std::string, std::vector<std::string>>& out_map) {
  std::ifstream in(cache_file, std::ios::binary);
  if (!in) return false;
  std::string line;
  if (!std::getline(in, line)) return false;
  if (!line.empty() && line.back() == '\r') line.pop_back();
  if (line != "# llvmvm-nta-v1") return false;
  out_map.clear();
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    size_t pos = 0;
    size_t tab = line.find('\t');
    std::string ar = (tab == std::string::npos) ? line : line.substr(0, tab);
    if (ar.empty()) continue;
    std::vector<std::string> members;
    if (tab != std::string::npos) {
      pos = tab + 1;
      while (pos <= line.size()) {
        size_t next = line.find('\t', pos);
        std::string_view part = (next == std::string::npos)
                                    ? std::string_view(line).substr(pos)
                                    : std::string_view(line).substr(pos, next - pos);
        if (!part.empty()) members.emplace_back(part);
        if (next == std::string::npos) break;
        pos = next + 1;
      }
    }
    out_map[std::move(ar)] = std::move(members);
  }
  return true;
}

bool saveNonThinArchivesCache(
    const fs::path& cache_file,
    const std::unordered_map<std::string, std::vector<std::string>>& ar_map) {
  std::vector<std::string> keys;
  keys.reserve(ar_map.size());
  for (const auto& [k, _] : ar_map) keys.push_back(k);
  std::sort(keys.begin(), keys.end());
  std::string content = "# llvmvm-nta-v1\n";
  for (const auto& k : keys) {
    content.append(k);
    auto it = ar_map.find(k);
    if (it != ar_map.end()) {
      for (const auto& m : it->second) {
        content.push_back('\t');
        content.append(m);
      }
    }
    content.push_back('\n');
  }
  return writeDirtyObjsTsvAtomic(cache_file, content);
}

bool loadDirtyObjectListFile(const fs::path& p,
                             std::vector<std::string>& out,
                             std::vector<std::string>* extra_hot_out = nullptr) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  out.clear();
  if (extra_hot_out) extra_hot_out->clear();
  std::string line;
  constexpr std::string_view kExtraHotPrefix = "# extra-hot: ";
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty()) continue;
    if (line[0] == '#') {
      if (extra_hot_out && std::string_view(line).starts_with(kExtraHotPrefix)) {
        std::string norm =
            normalizeNinjaRelPath(std::string_view(line).substr(kExtraHotPrefix.size()));
        if (!norm.empty() && isSafeRelativeSubpath(fs::path(norm))) {
          extra_hot_out->push_back(std::move(norm));
        }
      }
      continue;
    }
    std::string_view sv(line);
    if (size_t tab = sv.find('\t'); tab != std::string_view::npos) sv = sv.substr(0, tab);
    std::string norm = normalizeNinjaRelPath(sv);
    if (isObjectPath(norm)) out.push_back(std::move(norm));
  }
  std::sort(out.begin(), out.end());
  out.erase(std::unique(out.begin(), out.end()), out.end());
  if (extra_hot_out) {
    std::sort(extra_hot_out->begin(), extra_hot_out->end());
    extra_hot_out->erase(std::unique(extra_hot_out->begin(), extra_hot_out->end()),
                         extra_hot_out->end());
  }
  return true;
}

struct NinjaLogSnapshot {
  fs::path log_path;
  std::string header = "# ninja log v5";
  std::unordered_map<std::string, std::string> entries;
  bool valid = false;
};

bool parseNinjaLogFile(const fs::path& log_path,
                       std::string& header_out,
                       std::unordered_map<std::string, std::string>& entries_out) {
  std::ifstream in(log_path, std::ios::binary);
  if (!in) return false;
  entries_out.clear();
  header_out.clear();
  std::string line;
  bool first = true;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (first) {
      first = false;
      if (line.starts_with("# ninja log ")) {
        header_out = line;
        continue;
      }
    }
    if (line.empty() || line[0] == '#') continue;
    // Format: start_ms \t end_ms \t restat_mtime \t output_path \t cmd_hash
    size_t t1 = line.find('\t');
    size_t t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
    size_t t3 = (t2 == std::string::npos) ? std::string::npos : line.find('\t', t2 + 1);
    size_t t4 = (t3 == std::string::npos) ? std::string::npos : line.find('\t', t3 + 1);
    if (t4 == std::string::npos || t4 <= t3 + 1) continue;
    entries_out[line.substr(t3 + 1, t4 - t3 - 1)] = line;
  }
  return true;
}

NinjaLogSnapshot snapshotNinjaLog(const fs::path& abs_out) {
  NinjaLogSnapshot snap;
  snap.log_path = abs_out / ".ninja_log";
  std::error_code ec;
  if (!fs::is_regular_file(snap.log_path, ec)) return snap;
  std::string hdr;
  if (!parseNinjaLogFile(snap.log_path, hdr, snap.entries) || snap.entries.empty()) return snap;
  if (!hdr.empty()) snap.header = std::move(hdr);
  snap.valid = true;
  return snap;
}

bool mergeNinjaLogAfterBuild(NinjaLogSnapshot& snap) {
  if (!snap.valid) return true;
  std::string cur_header;
  std::unordered_map<std::string, std::string> cur_entries;
  const bool cur_ok = parseNinjaLogFile(snap.log_path, cur_header, cur_entries);
  bool lost_entries = !cur_ok;
  if (!lost_entries) {
    for (const auto& [out_path, _] : snap.entries) {
      if (!cur_entries.contains(out_path)) {
        lost_entries = true;
        break;
      }
    }
  }
  if (!lost_entries) {
    for (auto& [k, v] : cur_entries) snap.entries[k] = std::move(v);
    if (!cur_header.empty()) snap.header = std::move(cur_header);
    return true;
  }
  for (auto& [k, v] : cur_entries) snap.entries[k] = std::move(v);
  if (!cur_header.empty()) snap.header = std::move(cur_header);
  std::string merged;
  merged.reserve(snap.header.size() + 1 + snap.entries.size() * 128);
  merged.append(snap.header).push_back('\n');
  for (const auto& [_, line] : snap.entries) {
    merged.append(line).push_back('\n');
  }
  return writeDirtyObjsTsvAtomic(snap.log_path, merged);
}

int cmdBuildObjs(const std::vector<std::string>& args) {
  std::string out_dir_opt = "out/LlvmVm";
  std::vector<std::string> targets;
  std::vector<std::string> manifest_paths;
  std::vector<std::string> warmset_files;
  std::vector<std::string> warmset_dirs;
  std::vector<std::string> hot_gtest_filters;
  std::vector<std::string> hot_patterns;
  std::string build_cmd;
  std::string explain_cmd;
  std::string deps_log_opt;
  std::string write_dirty_list_opt;
  std::string input_dirty_list_opt;
  std::string overlay_dir_opt;
  bool reindex = false;
  bool full_reindex = false;
  bool include_order_only = true;
  bool auto_regen = true;
  bool skip_host_generators = false;
  bool lazy_dirty = false;
  bool phase1_only = false;
  uint64_t lazy_threshold = 0;
  bool lazy_threshold_explicit = false;
  bool use_shadow_cache = true;
  bool dry_run = false;
  bool keep_ninja_file = false;
  bool json_output = false;
  size_t jobs = 0;

  for (size_t i = 0; i < args.size(); ++i) {
    int tmp_int = 0;
    const std::string& a = args[i];
    if (a == "--out-dir" && i + 1 < args.size()) out_dir_opt = args[++i];
    else if (a.starts_with("--out-dir=")) out_dir_opt = a.substr(10);
    else if (a == "--target" && i + 1 < args.size()) targets.push_back(args[++i]);
    else if (a.starts_with("--target=")) targets.push_back(a.substr(9));
    else if (a == "--manifest" && i + 1 < args.size()) manifest_paths.push_back(args[++i]);
    else if (a.starts_with("--manifest=")) manifest_paths.push_back(a.substr(11));
    else if (a == "--warmset" && i + 1 < args.size()) warmset_files.push_back(args[++i]);
    else if (a.starts_with("--warmset=")) warmset_files.push_back(a.substr(10));
    else if (a == "--warmset-dir" && i + 1 < args.size()) warmset_dirs.push_back(args[++i]);
    else if (a.starts_with("--warmset-dir=")) warmset_dirs.push_back(a.substr(14));
    else if (a == "--hot-gtest-filter" && i + 1 < args.size()) hot_gtest_filters.push_back(args[++i]);
    else if (a.starts_with("--hot-gtest-filter=")) hot_gtest_filters.push_back(a.substr(19));
    else if (a == "--hot-pattern" && i + 1 < args.size()) hot_patterns.push_back(args[++i]);
    else if (a.starts_with("--hot-pattern=")) hot_patterns.push_back(a.substr(14));
    else if (a == "--build-cmd" && i + 1 < args.size()) build_cmd = args[++i];
    else if (a.starts_with("--build-cmd=")) build_cmd = a.substr(12);
    else if (a == "--explain-cmd" && i + 1 < args.size()) explain_cmd = args[++i];
    else if (a.starts_with("--explain-cmd=")) explain_cmd = a.substr(14);
    else if (a == "--deps-log" && i + 1 < args.size()) deps_log_opt = args[++i];
    else if (a.starts_with("--deps-log=")) deps_log_opt = a.substr(11);
    else if (a == "--write-dirty-list" && i + 1 < args.size()) write_dirty_list_opt = args[++i];
    else if (a.starts_with("--write-dirty-list=")) write_dirty_list_opt = a.substr(19);
    else if (a == "--input-dirty-list" && i + 1 < args.size()) input_dirty_list_opt = args[++i];
    else if (a.starts_with("--input-dirty-list=")) input_dirty_list_opt = a.substr(19);
    else if (a == "--overlay-dir" && i + 1 < args.size()) overlay_dir_opt = args[++i];
    else if (a.starts_with("--overlay-dir=")) overlay_dir_opt = a.substr(14);
    else if (a == "--reindex") reindex = true;
    else if (a == "--full-reindex") { reindex = true; full_reindex = true; }
    else if (a == "--no-order-only") include_order_only = false;
    else if (a == "--no-regen") auto_regen = false;
    else if (a == "--skip-host-generators") skip_host_generators = true;
    else if (a == "--lazy-dirty") lazy_dirty = true;
    else if (a == "--phase1-only") phase1_only = true;
    else if (a == "--lazy-threshold" || a.starts_with("--lazy-threshold=")) {
      std::string val;
      if (a == "--lazy-threshold") {
        if (i + 1 >= args.size()) {
          std::cerr << "Error: --lazy-threshold requires a non-negative integer.\n";
          return 1;
        }
        val = args[++i];
      } else {
        val = a.substr(17);
      }
      if (val.empty() ||
          !std::all_of(val.begin(), val.end(), [](unsigned char c) { return std::isdigit(c); })) {
        std::cerr << "Error: invalid --lazy-threshold value '" << val << "'.\n";
        return 1;
      }
      errno = 0;
      char* endp = nullptr;
      unsigned long long parsed = std::strtoull(val.c_str(), &endp, 10);
      if (errno != 0 || !endp || *endp != '\0') {
        std::cerr << "Error: invalid --lazy-threshold value '" << val << "'.\n";
        return 1;
      }
      lazy_threshold = static_cast<uint64_t>(parsed);
      lazy_threshold_explicit = true;
    }
    else if (a == "--no-shadow-cache") use_shadow_cache = false;
    else if (a == "--dry-run" || a == "-n") dry_run = true;
    else if (a == "--keep-ninja-file") keep_ninja_file = true;
    else if (a == "--json") json_output = true;
    else if (parseKeyValIntFlag(args, i, "--jobs", tmp_int) ||
             parseKeyValIntFlag(args, i, "-j", tmp_int)) {
      if (tmp_int > 0) jobs = static_cast<size_t>(tmp_int);
    } else if (a.size() > 2 && a.starts_with("-j") && parseIntOpt(a.substr(2), tmp_int)) {
      if (tmp_int > 0) jobs = static_cast<size_t>(tmp_int);
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else if (!a.starts_with("-") && targets.empty()) {
      targets.push_back(a);
    }
  }

  auto emitError = [&](const std::string& msg) -> int {
    if (json_output) {
      json::Value o = json::Value::object();
      o["ok"] = false;
      o["error"] = msg;
      std::cout << json::dump(o, 2) << "\n";
    } else {
      std::cerr << "Error: " << msg << "\n";
    }
    return 1;
  };

  if (targets.empty()) {
    return emitError("build-objs requires --target <name>.");
  }
  if (!manifest_paths.empty() && manifest_paths.size() != targets.size()) {
    return emitError("--manifest was passed " + std::to_string(manifest_paths.size()) +
                     " time(s) for " + std::to_string(targets.size()) +
                     " target(s); specify --manifest once per target or omit it.");
  }

  // Deduplicate repeated identical targets while preserving order (and paired manifests).
  {
    std::unordered_set<std::string> seen_t;
    std::vector<std::string> dedup_t;
    std::vector<std::string> dedup_m;
    for (size_t i = 0; i < targets.size(); ++i) {
      if (seen_t.insert(targets[i]).second) {
        dedup_t.push_back(targets[i]);
        if (!manifest_paths.empty()) dedup_m.push_back(manifest_paths[i]);
      }
    }
    targets = std::move(dedup_t);
    manifest_paths = std::move(dedup_m);
  }
  const std::string& primary_target = targets.front();
  const bool multi_target = (targets.size() > 1);
  // Build sorted canonical target list for cache key lookup (order-independent caching).
  std::vector<std::string> sorted_targets = targets;
  std::sort(sorted_targets.begin(), sorted_targets.end());
  // Map original target index -> sorted_targets index so outputs line up deterministically.
  std::unordered_map<std::string, size_t> target_to_sorted_idx;
  for (size_t i = 0; i < sorted_targets.size(); ++i) {
    target_to_sorted_idx[sorted_targets[i]] = i;
  }

  std::error_code ec;
  fs::path abs_out = fs::weakly_canonical(out_dir_opt, ec);
  if (ec) abs_out = fs::absolute(out_dir_opt, ec);

  if (!fs::exists(abs_out / "build.ninja", ec)) {
    return emitError("build.ninja not found in '" + abs_out.string() + "'");
  }

  // Auto-regenerate `build.ninja` before parsing link edges, because Ninja's built-in
  // generator check is skipped when `build.ninja` is loaded via `subninja` inside a wrapper.
  bool regenerated_ninja = false;
  bool would_regenerate = false;
  double regen_ms = 0.0;
  double regen_check_ms = 0.0;
  if (auto_regen) {
    if (auto plan = findNinjaRegenPlan(abs_out)) {
      RegenStatus rst = checkNinjaRegenNeeded(abs_out, *plan);
      regen_check_ms = rst.check_ms;
      if (rst.stale) {
        std::string regen_cmd;
        std::string regen_cwd;
        if (!plan->fallback_to_ninja && !plan->command.empty()) {
          regen_cmd = plan->command;
          regen_cwd = abs_out.string();
        } else {
          regen_cmd = shellQuote(resolveNinjaTool()) + " -C " + shellQuote(abs_out.string()) +
                      " build.ninja";
        }
        if (dry_run) {
          would_regenerate = true;
          if (json_output) {
            json::Value o = json::Value::object();
            o["ok"] = true;
            o["out_dir"] = abs_out.string();
            o["target"] = primary_target;
            if (multi_target) {
              json::Value::Array ta;
              for (const auto& t : targets) ta.emplace_back(t);
              o["targets"] = std::move(ta);
            }
            o["dry_run"] = true;
            o["regenerated_ninja"] = false;
            o["would_regenerate"] = true;
            o["regen_reason"] = rst.reason;
            o["regen_command"] = regen_cmd;
            o["regen_ms"] = 0.0;
            o["regen_check_ms"] = std::round(regen_check_ms * 100.0) / 100.0;
            o["build_ms"] = 0.0;
            o["reindexed"] = false;
            o["incremental_reindex"] = false;
            o["reindex_ms"] = 0.0;
            o["manifest_path"] = "";
            std::cout << json::dump(o, 2) << "\n";
          } else {
            std::cout << "build.ninja is stale (" << rst.reason
                      << "); would regenerate via: " << regen_cmd << " [dry-run]\n";
          }
          return 0;
        } else {
          if (!json_output) {
            std::cout << "Regenerating build.ninja (" << rst.reason << ")...\n";
          }
          const auto tr = std::chrono::steady_clock::now();
          std::string regen_out;
          int rrc = json_output ? runShellCommandInDir(regen_cwd, regen_cmd, regen_out)
                                : runShellCommandStreaming(regen_cwd, regen_cmd);
          regen_ms =
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tr)
                  .count();
          if (rrc != 0) {
            std::string msg = "build.ninja regeneration failed (exit " + std::to_string(rrc) + ")";
            if (!regen_out.empty()) msg += ":\n" + regen_out;
            return emitError(msg);
          }
          regenerated_ninja = true;
        }
      }
    }
  }

  if (overlay_dir_opt.empty()) {
    if (const char* env_ov = std::getenv("LLVMVM_OBJ_OVERLAY_DIR"); env_ov && *env_ov) {
      overlay_dir_opt = env_ov;
    }
  }

  const std::string safe_name =
      multi_target ? "multi" : sanitizeNinjaIdent(stripDotSlash(primary_target));
  const std::string pid_str = std::to_string(getpid());
  const std::string phony_root = "__llvmvm_nolink_" + safe_name;

  struct TempArtifactRemover {
    fs::path wrapper;
    fs::path shadow_dir;
    bool enabled = true;
    ~TempArtifactRemover() {
      if (enabled) {
        std::error_code e2;
        if (!wrapper.empty()) fs::remove(wrapper, e2);
        if (!shadow_dir.empty()) fs::remove_all(shadow_dir, e2);
      }
    }
  } remover{{}, {}, false};

  struct FlockGuard {
    int fd = -1;
    ~FlockGuard() {
      if (fd >= 0) ::close(fd);
    }
  } cache_lock;

  const bool persistent_cache = use_shadow_cache && !keep_ninja_file;
  std::string wrapper_name;
  fs::path wrapper_path;
  fs::path cache_entry_dir;
  NoLinkCacheMeta meta;
  bool shadow_cache_hit = false;
  double shadow_ms = 0.0;

  auto discoverAllEdges = [&](std::vector<NinjaLinkEdge>& edges_out,
                              std::vector<std::string>& sorted_outputs_out) -> Error {
    edges_out.clear();
    edges_out.reserve(sorted_targets.size());
    sorted_outputs_out.clear();
    sorted_outputs_out.reserve(sorted_targets.size());
    for (const auto& t : sorted_targets) {
      auto er = findNinjaLinkEdge(abs_out, t);
      if (!er.ok()) return er.error();
      sorted_outputs_out.push_back(er.value().output);
      edges_out.push_back(std::move(er.value()));
    }
    return Error::success();
  };

  auto writeMergedWrapperFile = [&](const fs::path& dst,
                                    const std::string& root_subninja,
                                    const std::vector<NinjaLinkEdge>& edges,
                                    uint64_t& explicit_cnt_out,
                                    uint64_t& implicit_cnt_out,
                                    uint64_t& solibs_cnt_out,
                                    uint64_t& oo_cnt_out) -> bool {
    std::vector<std::string> primary_inputs;
    std::vector<std::string> oo_inputs;
    std::unordered_set<std::string> seen_primary;
    std::unordered_set<std::string> seen_oo;
    std::unordered_set<std::string> seen_exp, seen_imp, seen_sol;
    for (const auto& edge : edges) {
      for (const auto& tok : edge.explicit_inputs) {
        if (tok.empty()) continue;
        seen_exp.insert(tok);
        if (seen_primary.insert(tok).second) primary_inputs.push_back(tok);
      }
      for (const auto& tok : edge.implicit_inputs) {
        if (tok.empty()) continue;
        seen_imp.insert(tok);
        if (seen_primary.insert(tok).second) primary_inputs.push_back(tok);
      }
      for (const auto& tok : edge.solibs) {
        if (tok.empty()) continue;
        seen_sol.insert(tok);
        if (seen_primary.insert(tok).second) primary_inputs.push_back(tok);
      }
    }
    if (include_order_only) {
      for (const auto& edge : edges) {
        for (const auto& tok : edge.order_only_inputs) {
          if (tok.empty()) continue;
          if (!seen_primary.contains(tok) && seen_oo.insert(tok).second) {
            oo_inputs.push_back(tok);
          }
        }
      }
    }
    explicit_cnt_out = static_cast<uint64_t>(seen_exp.size());
    implicit_cnt_out = static_cast<uint64_t>(seen_imp.size());
    solibs_cnt_out = static_cast<uint64_t>(seen_sol.size());
    oo_cnt_out = static_cast<uint64_t>(oo_inputs.size());

    // Use `subninja` (not `include`) so both standard ninja and alternate Ninja-compatible
    // build drivers load the graph cleanly without mutating scope, and chunk phony edges into
    // <=256 inputs each to avoid single-line or ARG_MAX limits.
    constexpr size_t kChunkSize = 256;
    std::string ninja_src;
    ninja_src.reserve(1024 + (primary_inputs.size() + oo_inputs.size()) * 64);
    ninja_src.append("ninja_required_version = 1.7.2\nsubninja ")
        .append(root_subninja)
        .push_back('\n');

    std::vector<std::string> in_chunks;
    for (size_t idx = 0; idx < primary_inputs.size(); idx += kChunkSize) {
      std::string cname = phony_root + "_in_" + std::to_string(idx / kChunkSize);
      in_chunks.push_back(cname);
      ninja_src.append("build ").append(cname).append(": phony");
      size_t end = std::min(primary_inputs.size(), idx + kChunkSize);
      for (size_t k = idx; k < end; ++k) {
        ninja_src.push_back(' ');
        ninja_src.append(primary_inputs[k]);
      }
      ninja_src.push_back('\n');
    }

    std::vector<std::string> oo_chunks;
    for (size_t idx = 0; idx < oo_inputs.size(); idx += kChunkSize) {
      std::string cname = phony_root + "_oo_" + std::to_string(idx / kChunkSize);
      oo_chunks.push_back(cname);
      ninja_src.append("build ").append(cname).append(": phony");
      size_t end = std::min(oo_inputs.size(), idx + kChunkSize);
      for (size_t k = idx; k < end; ++k) {
        ninja_src.push_back(' ');
        ninja_src.append(oo_inputs[k]);
      }
      ninja_src.push_back('\n');
    }

    ninja_src.append("build ").append(phony_root).append(": phony");
    for (const auto& c : in_chunks) ninja_src.append(" ").append(c);
    if (!oo_chunks.empty()) {
      ninja_src.append(" ||");
      for (const auto& c : oo_chunks) ninja_src.append(" ").append(c);
    }
    ninja_src.push_back('\n');

    return writeStringToFile(dst, ninja_src);
  };

  if (persistent_cache) {
    std::string key_seed("llvmvm-nolink-cache-v2\0", 23);
    for (const auto& t : sorted_targets) {
      key_seed.append(t);
      key_seed.push_back('\0');
    }
    key_seed.push_back(include_order_only ? '1' : '0');
    key_seed.push_back(skip_host_generators ? '1' : '0');
    const std::string entry_name = safe_name + "_" + sha256Hex(key_seed).substr(0, 16);
    const std::string cache_rel_dir = ".llvmvm_nolink_cache/" + entry_name;
    const fs::path cache_root = abs_out / ".llvmvm_nolink_cache";
    cache_entry_dir = cache_root / entry_name;
    wrapper_name = cache_rel_dir + "/wrapper.ninja";
    wrapper_path = cache_entry_dir / "wrapper.ninja";

    fs::create_directories(cache_entry_dir, ec);
    if (!ec) {
      ::chmod(cache_root.c_str(), 0700);
      ::chmod(cache_entry_dir.c_str(), 0700);
      fs::path lock_path = cache_root / (entry_name + ".lock");
      cache_lock.fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
      if (cache_lock.fd >= 0) {
        while (::flock(cache_lock.fd, LOCK_EX) < 0 && errno == EINTR) {}
      }
    }

    const auto t_cache = std::chrono::steady_clock::now();
    if (tryLoadNoLinkCache(abs_out, cache_entry_dir, sorted_targets, include_order_only,
                           skip_host_generators, meta)) {
      shadow_cache_hit = true;
      meta.link_output = meta.target_outputs[target_to_sorted_idx[primary_target]];
      shadow_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_cache)
              .count();
    } else {
      std::vector<NinjaLinkEdge> edges;
      std::vector<std::string> sorted_outputs;
      if (Error derr = discoverAllEdges(edges, sorted_outputs); !derr.ok()) {
        return emitError(derr.message);
      }

      std::string root_subninja = "build.ninja";
      std::vector<std::string> exec_basenames;
      std::vector<std::string> touched_files;
      fs::remove(cache_entry_dir / "meta.json", ec);
      fs::remove(cache_entry_dir / "non_thin_archives.tsv", ec);
      fs::remove_all(cache_entry_dir / "shadow", ec);

      if (skip_host_generators) {
        const std::string shadow_rel_name = cache_rel_dir + "/shadow";
        auto sh_res = shadowNinjaWithoutHostGenerators(abs_out, shadow_rel_name, sorted_outputs);
        if (!sh_res.ok()) {
          return emitError(sh_res.error().message);
        }
        shadow_ms = sh_res.value().elapsed_ms;
        meta.skipped_names = std::move(sh_res.value().skipped_names);
        meta.rewrote_root = sh_res.value().rewrote_root;
        exec_basenames = std::move(sh_res.value().exec_basenames);
        touched_files = std::move(sh_res.value().touched_files);
        if (meta.rewrote_root) {
          root_subninja = shadow_rel_name + "/build.ninja";
        }
      } else {
        touched_files.push_back("build.ninja");
        if (fs::is_regular_file(abs_out / "toolchain.ninja", ec)) {
          touched_files.push_back("toolchain.ninja");
        }
      }

      if (!writeMergedWrapperFile(wrapper_path, root_subninja, edges, meta.explicit_count,
                                  meta.implicit_count, meta.solibs_count,
                                  meta.order_only_count)) {
        return emitError("failed to write cached ninja wrapper '" + wrapper_path.string() + "'");
      }

      const size_t primary_sidx = target_to_sorted_idx[primary_target];
      meta.link_output = edges[primary_sidx].output;
      meta.link_rule = edges[primary_sidx].rule;
      meta.source_ninja = edges[primary_sidx].source_ninja;
      meta.target_outputs = sorted_outputs;

      for (const auto& edge : edges) {
        if (!edge.source_ninja.empty()) touched_files.push_back(edge.source_ninja);
      }
      std::sort(touched_files.begin(), touched_files.end());
      touched_files.erase(std::unique(touched_files.begin(), touched_files.end()),
                          touched_files.end());
      std::vector<ShadowFileStamp> stamps;
      stamps.reserve(touched_files.size());
      for (const auto& rf : touched_files) {
        ShadowFileStamp st;
        if (statRelFileStamp(abs_out, rf, st)) stamps.push_back(std::move(st));
      }
      (void)writeNoLinkCacheMeta(cache_entry_dir, sorted_targets, include_order_only,
                                 skip_host_generators, meta, exec_basenames, stamps);
    }
  } else {
    std::vector<NinjaLinkEdge> edges;
    std::vector<std::string> sorted_outputs;
    if (Error derr = discoverAllEdges(edges, sorted_outputs); !derr.ok()) {
      return emitError(derr.message);
    }

    wrapper_name = "llvmvm_nolink_" + safe_name + "_" + pid_str + ".ninja";
    wrapper_path = abs_out / wrapper_name;
    const std::string shadow_dir_name = ".llvmvm_tmp_" + pid_str;
    const fs::path shadow_dir = abs_out / shadow_dir_name;
    remover = TempArtifactRemover{wrapper_path, shadow_dir, !keep_ninja_file};

    std::string root_subninja = "build.ninja";
    if (skip_host_generators) {
      auto sh_res = shadowNinjaWithoutHostGenerators(abs_out, shadow_dir_name, sorted_outputs);
      if (!sh_res.ok()) {
        return emitError(sh_res.error().message);
      }
      shadow_ms = sh_res.value().elapsed_ms;
      meta.skipped_names = std::move(sh_res.value().skipped_names);
      meta.rewrote_root = sh_res.value().rewrote_root;
      if (meta.rewrote_root) {
        root_subninja = shadow_dir_name + "/build.ninja";
      }
    }

    if (!writeMergedWrapperFile(wrapper_path, root_subninja, edges, meta.explicit_count,
                                meta.implicit_count, meta.solibs_count,
                                meta.order_only_count)) {
      return emitError("failed to write temporary ninja wrapper '" + wrapper_path.string() + "'");
    }

    const size_t primary_sidx = target_to_sorted_idx[primary_target];
    meta.link_output = edges[primary_sidx].output;
    meta.link_rule = edges[primary_sidx].rule;
    meta.source_ninja = edges[primary_sidx].source_ninja;
    meta.target_outputs = sorted_outputs;
  }

  if (build_cmd.empty()) {
    if (const char* env_cmd = std::getenv("LLVMVM_BUILD_CMD"); env_cmd && *env_cmd) {
      build_cmd = env_cmd;
    }
  }
  if (explain_cmd.empty()) {
    if (const char* env_ecmd = std::getenv("LLVMVM_EXPLAIN_CMD"); env_ecmd && *env_ecmd) {
      explain_cmd = env_ecmd;
    }
  }
  if (deps_log_opt.empty()) {
    if (const char* env_dl = std::getenv("LLVMVM_NINJA_DEPS_LOG"); env_dl && *env_dl) {
      deps_log_opt = env_dl;
    }
  }
  if (!lazy_threshold_explicit) {
    if (const char* env_lt = std::getenv("LLVMVM_LAZY_THRESHOLD"); env_lt && *env_lt) {
      std::string_view sv(env_lt);
      if (!sv.empty() &&
          std::all_of(sv.begin(), sv.end(), [](unsigned char c) { return std::isdigit(c); })) {
        errno = 0;
        char* endp = nullptr;
        unsigned long long parsed = std::strtoull(env_lt, &endp, 10);
        if (errno == 0 && endp && *endp == '\0') {
          lazy_threshold = static_cast<uint64_t>(parsed);
        }
      }
    }
  }
  if (hot_gtest_filters.empty()) {
    if (const char* env_hgf = std::getenv("LLVMVM_HOT_GTEST_FILTER"); env_hgf && *env_hgf) {
      std::string_view sv(env_hgf);
      size_t pos = 0;
      while (pos <= sv.size()) {
        size_t end = sv.find_first_of(";\n", pos);
        std::string_view tok = (end == std::string_view::npos) ? sv.substr(pos)
                                                               : sv.substr(pos, end - pos);
        tok = util::trim(tok);
        if (!tok.empty()) hot_gtest_filters.emplace_back(tok);
        if (end == std::string_view::npos) break;
        pos = end + 1;
      }
    }
  }
  if (hot_patterns.empty()) {
    if (const char* env_hp = std::getenv("LLVMVM_HOT_PATTERN"); env_hp && *env_hp) {
      std::string_view sv(env_hp);
      size_t pos = 0;
      while (pos <= sv.size()) {
        size_t end = sv.find_first_of(";:, \t\n", pos);
        std::string_view tok = (end == std::string_view::npos) ? sv.substr(pos)
                                                               : sv.substr(pos, end - pos);
        tok = util::trim(tok);
        if (!tok.empty()) hot_patterns.emplace_back(tok);
        if (end == std::string_view::npos) break;
        pos = end + 1;
      }
    }
  }
  std::vector<util::GtestFilterPathMatcher> hot_gtest_matchers;
  hot_gtest_matchers.reserve(hot_gtest_filters.size());
  for (const auto& f : hot_gtest_filters) {
    auto m = util::GtestFilterPathMatcher::compile(f);
    if (!m.empty()) hot_gtest_matchers.push_back(std::move(m));
  }
  const bool has_hot_gtest_filter = !hot_gtest_matchers.empty();
  if (phase1_only && !lazy_dirty) {
    return emitError("--phase1-only requires --lazy-dirty");
  }
  if (!input_dirty_list_opt.empty() && !lazy_dirty) {
    return emitError("--input-dirty-list requires --lazy-dirty");
  }
  if (!input_dirty_list_opt.empty() && phase1_only) {
    return emitError("--input-dirty-list cannot be combined with --phase1-only");
  }
  const std::string out_dir_str = abs_out.string();
  std::string run_cwd;
  fs::path abs_overlay;
  std::vector<OverlayBaseSnapshot> overlay_snaps;
  if (!overlay_dir_opt.empty()) {
    abs_overlay = fs::absolute(overlay_dir_opt, ec).lexically_normal();
    if (!dry_run && !phase1_only) overlay_snaps = snapshotOverlayBaseStates(abs_out, abs_overlay);
  }

  double build_ms = 0.0;
  double lazy_phase1_ms = 0.0;
  double p1_explain_ms = 0.0;
  double p1_build_ms = 0.0;
  double lazy_split_ms = 0.0;
  double split_archive_ms = 0.0;
  double split_source_ms = 0.0;
  double split_warmset_ms = 0.0;
  uint64_t phase1_codegen_count = 0;
  uint64_t phase1_iters = 0;
  uint64_t restat_unchanged_count = 0;
  uint64_t dirty_objs_total = 0;
  uint64_t hot_objs_count = 0;
  uint64_t lazy_objs_count = 0;
  uint64_t hot_filter_promoted = 0;
  uint64_t deferred_test_objs = 0;
  bool lazy_threshold_promoted = false;
  std::string dirty_tsv_path;
  std::string dirty_list_path;
  uint64_t dirty_list_count = 0;

  // Preserve cumulative `.ninja_log` entries across custom `--build-cmd` drivers that rewrite
  // or truncate `.ninja_log` to only the current build graph.
  NinjaLogSnapshot ninja_log_snap;
  if (!build_cmd.empty() && !dry_run) {
    ninja_log_snap = snapshotNinjaLog(abs_out);
  }

  struct TempFileGuard {
    std::vector<fs::path> paths;
    ~TempFileGuard() {
      std::error_code e2;
      for (const auto& p : paths) fs::remove_all(p, e2);
    }
  } temp_files;

  const bool need_explain =
      input_dirty_list_opt.empty() && (lazy_dirty || !write_dirty_list_opt.empty());
  std::string introspect_ninja;
  std::string explain_wrapper_name = wrapper_name;
  std::string exp1;
  bool exp1_used_file = false;
  bool exp1_file_exists = false;
  std::string exp1_stdout;
  std::vector<std::string> p1_dirty;
  uint64_t explain_seq = 0;

  auto explainIndicatesClean = [](std::string_view raw_stdout,
                                  bool used_explain_file,
                                  bool explain_file_exists) {
    if (raw_stdout.find("no work to do") != std::string_view::npos ||
        raw_stdout.find("Nothing to do") != std::string_view::npos ||
        raw_stdout.find("nothing to do") != std::string_view::npos ||
        raw_stdout.find("up to date") != std::string_view::npos) {
      return true;
    }
    return used_explain_file && (explain_file_exists || raw_stdout.empty());
  };
  auto runExplain = [&](std::string& out_buf,
                        bool& used_explain_file_out,
                        bool& explain_file_exists_out,
                        std::string& raw_stdout_out) -> int {
    used_explain_file_out = false;
    explain_file_exists_out = false;
    raw_stdout_out.clear();
    if (explain_cmd.empty()) {
      std::string ecmd = shellQuote(introspect_ninja) + " -C " + shellQuote(out_dir_str) +
                         " -f " + shellQuote(explain_wrapper_name) + " -n -d explain " +
                         shellQuote(phony_root);
      int rc = runShellCommandInDir("", ecmd, out_buf);
      raw_stdout_out = out_buf;
      return rc;
    }
    std::string ecmd = explain_cmd;
    const bool has_ef = (ecmd.find("{explain_file}") != std::string::npos);
    fs::path ef_path;
    if (has_ef) {
      used_explain_file_out = true;
      std::error_code e2;
      ef_path = fs::temp_directory_path(e2) /
                ("llvmvm_explain_" + pid_str + "_" + std::to_string(++explain_seq) + ".log");
      fs::remove(ef_path, e2);
      temp_files.paths.push_back(ef_path);
      ecmd = replaceAll(ecmd, "{explain_file}", shellQuote(ef_path.string()));
    }
    ecmd = replaceAll(ecmd, "{out_dir}", shellQuote(out_dir_str));
    ecmd = replaceAll(ecmd, "{ninja_file}", shellQuote(explain_wrapper_name));
    ecmd = replaceAll(ecmd, "{targets}", shellQuote(phony_root));
    int rc = runShellCommandInDir(out_dir_str, ecmd, raw_stdout_out);
    if (has_ef) {
      std::error_code e2;
      explain_file_exists_out = fs::is_regular_file(ef_path, e2);
      out_buf.clear();
      if (explain_file_exists_out) {
        std::ifstream in(ef_path, std::ios::binary);
        out_buf.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
      }
      fs::remove(ef_path, e2);
    } else {
      out_buf = raw_stdout_out;
    }
    return rc;
  };
  auto checkMissingLogEntries = [](std::string_view out, std::string& err_out) -> bool {
    constexpr std::string_view kNeedle = "ninja explain: command line not found in log for ";
    constexpr size_t kMaxMissingLog = 100;
    size_t count = 0;
    size_t pos = 0;
    while ((pos = out.find(kNeedle, pos)) != std::string_view::npos) {
      ++count;
      pos += kNeedle.size();
    }
    if (count > kMaxMissingLog) {
      err_out = "lazy-dirty aborted: " + std::to_string(count) +
                " existing output(s) are missing from '.ninja_log' "
                "(truncated or incomplete log). Restore/regenerate a complete "
                "'.ninja_log' with a full build, or run build-objs without --lazy-dirty.";
      return false;
    }
    return true;
  };
  auto writeDirtyListFile = [&](const std::vector<std::string>& objs,
                                const std::vector<std::string>& extra_hot = {}) -> bool {
    std::string content;
    content.reserve((objs.size() + extra_hot.size()) * 64);
    for (const auto& o : objs) {
      content.append(o).push_back('\n');
    }
    for (const auto& ex : extra_hot) {
      content.append("# extra-hot: ").append(ex).push_back('\n');
    }
    fs::path dl_path(write_dirty_list_opt);
    if (!writeDirtyObjsTsvAtomic(dl_path, content)) {
      emitError("failed to write dirty object list '" + dl_path.string() + "'");
      return false;
    }
    fs::path abs_dl = fs::absolute(dl_path, ec).lexically_normal();
    dirty_list_path = ec ? dl_path.string() : abs_dl.string();
    dirty_list_count = static_cast<uint64_t>(objs.size());
    return true;
  };

  if (need_explain) {
    introspect_ninja = resolveIntrospectNinjaTool(abs_out);
    // Optional read-only deps-log bridge when an out-dir stores Ninja v4 deps under an
    // alternate filename (without creating a permanent `.ninja_deps` in `abs_out`).
    if (explain_cmd.empty() && !deps_log_opt.empty()) {
      fs::path dl_rel(deps_log_opt);
      if (!isSafeRelativeSubpath(dl_rel)) {
        return emitError("invalid --deps-log relative path '" + deps_log_opt + "'");
      }
      fs::path alt_deps = abs_out / dl_rel;
      if (!fs::exists(abs_out / ".ninja_deps", ec) && fs::is_regular_file(alt_deps, ec)) {
        const std::string deps_dir_name = ".llvmvm_deps_" + pid_str;
        const fs::path deps_dir = abs_out / deps_dir_name;
        fs::remove_all(deps_dir, ec);
        fs::create_directories(deps_dir, ec);
        if (ec) {
          return emitError("failed to create temporary deps-log dir '" + deps_dir.string() +
                           "': " + ec.message());
        }
        ::chmod(deps_dir.c_str(), 0700);
        temp_files.paths.push_back(deps_dir);
        fs::path deps_target = fs::relative(alt_deps, deps_dir, ec);
        if (ec || deps_target.empty()) deps_target = alt_deps;
        fs::create_symlink(deps_target, deps_dir / ".ninja_deps", ec);
        if (ec) {
          return emitError("failed to symlink alternate deps log '" + alt_deps.string() +
                           "': " + ec.message());
        }
        if (fs::is_regular_file(abs_out / ".ninja_log", ec)) {
          fs::create_symlink(fs::path("../.ninja_log"), deps_dir / ".ninja_log", ec);
        }
        explain_wrapper_name = "llvmvm_exp_" + safe_name + "_" + pid_str + ".ninja";
        fs::path exp_path = abs_out / explain_wrapper_name;
        std::string exp_src = "ninja_required_version = 1.7.2\nbuilddir = " + deps_dir_name +
                              "\nsubninja " + escapeNinjaPath(wrapper_name) + "\n";
        if (!writeStringToFile(exp_path, exp_src)) {
          return emitError("failed to write explain wrapper '" + exp_path.string() + "'");
        }
        temp_files.paths.push_back(exp_path);
      }
    }

    const auto t_p1 = std::chrono::steady_clock::now();
    int erc1 = runExplain(exp1, exp1_used_file, exp1_file_exists, exp1_stdout);
    const double exp1_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_p1).count();
    if (erc1 != 0) {
      return emitError("build-objs explain failed (exit " + std::to_string(erc1) + "):\n" +
                       (exp1_stdout.empty() ? exp1 : exp1_stdout));
    }
    if (std::string log_err; !checkMissingLogEntries(exp1, log_err)) {
      return emitError(log_err);
    }
    p1_dirty = parseExplainDirtyOutputs(exp1);
    if (p1_dirty.empty() && !explainIndicatesClean(exp1_stdout, exp1_used_file, exp1_file_exists)) {
      return emitError("introspection tool '" +
                       (explain_cmd.empty() ? introspect_ninja : explain_cmd) +
                       "' did not emit explain output; check --explain-cmd or set "
                       "LLVMVM_NINJA/NINJA to a Ninja binary supporting `-n -d explain`.");
    }
    if (!lazy_dirty && !write_dirty_list_opt.empty()) {
      std::vector<std::string> list_objs;
      for (const auto& p : p1_dirty) {
        if (isObjectPath(p)) list_objs.push_back(p);
      }
      std::sort(list_objs.begin(), list_objs.end());
      list_objs.erase(std::unique(list_objs.begin(), list_objs.end()), list_objs.end());
      if (!writeDirtyListFile(list_objs)) return 1;
    }
    if (lazy_dirty) {
      lazy_phase1_ms = exp1_ms;
      p1_explain_ms = exp1_ms;
    }
  }

  if (!lazy_dirty) {
    if (dry_run && !write_dirty_list_opt.empty()) {
      if (!json_output) {
        std::cout << "build-objs wrote " << dirty_list_count << " dirty object(s) to '"
                  << dirty_list_path << "' [dry-run].\n";
      }
    } else {
      std::string cmd = buildNinjaInvocation(build_cmd, out_dir_str, wrapper_name, wrapper_path,
                                             phony_root, jobs, dry_run, run_cwd);
      if (!json_output) {
        if (multi_target) {
          std::cout << "Building merged link inputs for " << targets.size() << " targets (";
          for (size_t i = 0; i < targets.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << targets[i];
          }
          std::cout << "; " << meta.explicit_count << " explicit, "
                    << meta.implicit_count << " implicit, "
                    << meta.solibs_count << " solibs, "
                    << meta.order_only_count << " order-only";
        } else {
          std::cout << "Building link inputs for '" << meta.link_output << "' ("
                    << meta.explicit_count << " explicit, "
                    << meta.implicit_count << " implicit, "
                    << meta.solibs_count << " solibs, "
                    << meta.order_only_count << " order-only; skipping '" << meta.link_rule << "'";
        }
        if (skip_host_generators) {
          std::cout << ", " << meta.skipped_names.size() << " host generator(s)";
        }
        if (shadow_cache_hit) std::cout << ", cache hit";
        std::cout << ")" << (dry_run ? " [dry-run]" : "") << "...\n";
      }

      const auto t_build = std::chrono::steady_clock::now();
      std::string build_out;
      int rc = json_output ? runShellCommandInDir(run_cwd, cmd, build_out)
                           : runShellCommandStreaming(run_cwd, cmd);
      build_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_build)
              .count();
      if (!mergeNinjaLogAfterBuild(ninja_log_snap)) {
        return emitError("failed to merge '.ninja_log' after custom --build-cmd");
      }
      if (rc != 0) {
        std::string msg = "build-objs failed (exit " + std::to_string(rc) + ")";
        if (!build_out.empty()) msg += ":\n" + build_out;
        return emitError(msg);
      }

      // Full build-objs clears any prior lazy-dirty guard file.
      if (!dry_run) {
        fs::remove(abs_out / ".llvmvm_dirty_objs.tsv", ec);
        if (!abs_overlay.empty()) fs::remove(abs_overlay / ".llvmvm_dirty_objs.tsv", ec);
      }
    }
  } else {
    // Two-phase FR-017a / FR-023a lazy-dirty flow:
    //   Phase 1: Eagerly build dirty codegen/data outputs (fixed-point loop for 1-hop explain
    //            runners, with content-hash restat guard). Skipped when --input-dirty-list is set.
    //   Phase 2: Split dirty .o files into D_hot (build now) vs D_lazy (defer to VM).
    if (introspect_ninja.empty()) introspect_ninja = resolveIntrospectNinjaTool(abs_out);
    std::unordered_set<std::string> excluded_p1;
    for (const auto& to : meta.target_outputs) excluded_p1.insert(normalizeNinjaRelPath(to));
    for (const auto& sn : meta.skipped_names) excluded_p1.insert(normalizeNinjaRelPath(sn));

    std::unordered_set<std::string> phase1_gen_sources;
    std::unordered_set<std::string> restat_unchanged_p1;
    std::unordered_set<std::string> seen_p1_outputs;
    std::vector<std::string> dirty_objs;
    std::vector<std::string> dirty_archives;
    std::vector<std::string> dirty_extra_hot;
    int64_t dirty_since_ns = 0;

    if (!input_dirty_list_opt.empty()) {
      if (!loadDirtyObjectListFile(input_dirty_list_opt, dirty_objs, &dirty_extra_hot)) {
        return emitError("failed to read --input-dirty-list '" + input_dirty_list_opt + "'");
      }
      dirty_objs_total = static_cast<uint64_t>(dirty_objs.size());
      dirty_since_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();
    } else {
      const auto t_p1_build = std::chrono::steady_clock::now();
      const size_t max_p1_iters = explain_cmd.empty() ? 1 : 8;
      std::string exp_cur = std::move(exp1);
      bool exp_cur_used_file = exp1_used_file;
      bool exp_cur_file_exists = exp1_file_exists;
      std::string exp_cur_stdout = std::move(exp1_stdout);
      std::vector<std::string> cur_dirty = std::move(p1_dirty);
      std::vector<std::string> prev_p1_targets;
      bool built_last_iter = false;

      for (size_t iter = 0; iter < max_p1_iters; ++iter) {
        built_last_iter = false;
        if (iter > 0) {
          const auto t_ex = std::chrono::steady_clock::now();
          int erc = runExplain(exp_cur, exp_cur_used_file, exp_cur_file_exists, exp_cur_stdout);
          p1_explain_ms +=
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ex)
                  .count();
          if (erc != 0) {
            return emitError("lazy-dirty Phase 1 explain failed (iter " +
                             std::to_string(iter + 1) + ", exit " + std::to_string(erc) + "):\n" +
                             (exp_cur_stdout.empty() ? exp_cur : exp_cur_stdout));
          }
          if (std::string log_err; !checkMissingLogEntries(exp_cur, log_err)) {
            return emitError(log_err);
          }
          cur_dirty = parseExplainDirtyOutputs(exp_cur);
          if (cur_dirty.empty() &&
              !explainIndicatesClean(exp_cur_stdout, exp_cur_used_file, exp_cur_file_exists)) {
            return emitError("lazy-dirty Phase 1 introspection tool did not emit explain output.");
          }
        }

        std::vector<std::string> p1_targets;
        for (const auto& p : cur_dirty) {
          if (isPhase1CodegenOutput(p, excluded_p1) && !restat_unchanged_p1.contains(p)) {
            p1_targets.push_back(p);
          }
        }
        std::sort(p1_targets.begin(), p1_targets.end());
        p1_targets.erase(std::unique(p1_targets.begin(), p1_targets.end()), p1_targets.end());
        for (const auto& p : p1_targets) seen_p1_outputs.insert(p);
        if (p1_targets.empty()) break;
        if (dry_run) break;
        if (iter > 0 && p1_targets == prev_p1_targets) break;
        prev_p1_targets = p1_targets;
        ++phase1_iters;

        // Snapshot existing Phase 1 outputs for content-hash restat guard.
        std::vector<Phase1FileSnap> p1_snaps;
        p1_snaps.reserve(p1_targets.size());
        for (const auto& p : p1_targets) {
          Phase1FileSnap sn;
          if (snapshotPhase1File(abs_out / p, p, sn)) p1_snaps.push_back(std::move(sn));
        }

        const std::string p1_name = "llvmvm_p1_" + safe_name + "_" + pid_str + "_" +
                                    std::to_string(iter) + ".ninja";
        const fs::path p1_path = abs_out / p1_name;
        const std::string p1_phony = "__llvmvm_p1_" + safe_name + "_" + std::to_string(iter);
        if (!writeChunkedPhonyWrapper(p1_path, wrapper_name, p1_phony, p1_targets)) {
          return emitError("failed to write Phase 1 codegen wrapper '" + p1_path.string() + "'");
        }
        temp_files.paths.push_back(p1_path);
        std::string p1_cmd = buildNinjaInvocation(build_cmd, out_dir_str, p1_name, p1_path,
                                                  p1_phony, jobs, false, run_cwd);
        if (!json_output) {
          std::cout << "lazy-dirty Phase 1 (iter " << (iter + 1) << "): building "
                    << p1_targets.size() << " codegen/data output(s)...\n";
        }
        std::string p1_out;
        const auto t_pb = std::chrono::steady_clock::now();
        int p1_rc = json_output ? runShellCommandInDir(run_cwd, p1_cmd, p1_out)
                                : runShellCommandStreaming(run_cwd, p1_cmd);
        p1_build_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_pb)
                .count();
        if (!mergeNinjaLogAfterBuild(ninja_log_snap)) {
          return emitError("failed to merge '.ninja_log' after lazy-dirty Phase 1");
        }
        if (p1_rc != 0) {
          std::string msg =
              "lazy-dirty Phase 1 codegen failed (exit " + std::to_string(p1_rc) + ")";
          if (!p1_out.empty()) msg += ":\n" + p1_out;
          return emitError(msg);
        }
        built_last_iter = true;

        std::unordered_set<std::string> unchanged_this_iter;
        for (const auto& before : p1_snaps) {
          Phase1FileSnap after;
          fs::path full_p = abs_out / before.rel_path;
          if (!snapshotPhase1File(full_p, before.rel_path, after)) continue;
          if (after.size == before.size && after.hash == before.hash) {
            if (after.mtim.tv_sec != before.mtim.tv_sec ||
                after.mtim.tv_nsec != before.mtim.tv_nsec) {
              struct timespec ts[2] = {before.atim, before.mtim};
              (void)::utimensat(AT_FDCWD, full_p.c_str(), ts, 0);
            }
            restat_unchanged_p1.insert(before.rel_path);
            unchanged_this_iter.insert(before.rel_path);
            ++restat_unchanged_count;
          }
        }
        for (const auto& p : p1_targets) {
          if (isSourceCodePath(p) && !unchanged_this_iter.contains(p)) {
            phase1_gen_sources.insert(p);
          }
        }
      }
      phase1_codegen_count = static_cast<uint64_t>(seen_p1_outputs.size());
      lazy_phase1_ms +=
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_p1_build)
              .count();

      dirty_since_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();

      if (!dry_run && built_last_iter) {
        const auto t_ex2 = std::chrono::steady_clock::now();
        int erc2 = runExplain(exp_cur, exp_cur_used_file, exp_cur_file_exists, exp_cur_stdout);
        p1_explain_ms +=
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ex2)
                .count();
        if (erc2 != 0) {
          return emitError("lazy-dirty Phase 2 explain failed (exit " + std::to_string(erc2) +
                           "):\n" + (exp_cur_stdout.empty() ? exp_cur : exp_cur_stdout));
        }
        if (std::string log_err; !checkMissingLogEntries(exp_cur, log_err)) {
          return emitError(log_err);
        }
        cur_dirty = parseExplainDirtyOutputs(exp_cur);
        if (cur_dirty.empty() &&
            !explainIndicatesClean(exp_cur_stdout, exp_cur_used_file, exp_cur_file_exists)) {
          return emitError("lazy-dirty Phase 2 introspection tool did not emit explain output.");
        }
      }

      for (const auto& p : cur_dirty) {
        if (isObjectPath(p)) {
          dirty_objs.push_back(p);
        } else if (p.ends_with(".a")) {
          dirty_archives.push_back(p);
        } else if (!excluded_p1.contains(p) &&
                   (p.ends_with(".rlib") || p.ends_with(".so") || p.ends_with(".so.TOC"))) {
          dirty_extra_hot.push_back(p);
        }
      }
      std::sort(dirty_objs.begin(), dirty_objs.end());
      dirty_objs.erase(std::unique(dirty_objs.begin(), dirty_objs.end()), dirty_objs.end());
      std::sort(dirty_extra_hot.begin(), dirty_extra_hot.end());
      dirty_extra_hot.erase(std::unique(dirty_extra_hot.begin(), dirty_extra_hot.end()),
                            dirty_extra_hot.end());
      dirty_objs_total = static_cast<uint64_t>(dirty_objs.size());
      if (!write_dirty_list_opt.empty()) {
        if (!writeDirtyListFile(dirty_objs, dirty_extra_hot)) return 1;
      }
    }

    if (phase1_only) {
      if (json_output) {
        json::Value o = json::Value::object();
        o["ok"] = true;
        o["out_dir"] = out_dir_str;
        o["target"] = primary_target;
        o["lazy_dirty"] = true;
        o["phase1_only"] = true;
        o["dry_run"] = dry_run;
        o["phase1_codegen_targets"] = phase1_codegen_count;
        o["phase1_iters"] = phase1_iters;
        o["restat_unchanged_targets"] = restat_unchanged_count;
        o["dirty_objs_total"] = dirty_objs_total;
        o["lazy_phase1_ms"] = std::round(lazy_phase1_ms * 100.0) / 100.0;
        o["p1_explain_ms"] = std::round(p1_explain_ms * 100.0) / 100.0;
        o["p1_build_ms"] = std::round(p1_build_ms * 100.0) / 100.0;
        if (!dirty_list_path.empty()) {
          o["dirty_list_path"] = dirty_list_path;
          o["dirty_list_count"] = dirty_list_count;
        }
        std::cout << json::dump(o, 2) << "\n";
      } else {
        std::cout << "lazy-dirty phase1-only OK in " << std::fixed << std::setprecision(1)
                  << lazy_phase1_ms << " ms (" << phase1_codegen_count << " codegen, "
                  << restat_unchanged_count << " restat-unchanged, " << dirty_objs_total
                  << " dirty obj(s))\n";
      }
      return 0;
    }

    const auto t_split = std::chrono::steady_clock::now();
    const auto t_ar = std::chrono::steady_clock::now();

    // Any dirty non-thin archive promotes both its member objects and the archive itself to D_hot.
    std::unordered_set<std::string> non_thin_members;
    std::vector<std::string> non_thin_archives;
    std::unordered_set<std::string> seen_nt_ar;
    std::vector<std::string> direct_nt_ar;
    for (const auto& ar : dirty_archives) {
      if (!isSafeRelativeSubpath(fs::path(ar))) continue;
      fs::path ar_path = abs_out / ar;
      if (fs::exists(ar_path, ec) && !isThinArchiveFile(ar_path) &&
          seen_nt_ar.insert(ar).second) {
        non_thin_archives.push_back(ar);
        direct_nt_ar.push_back(ar);
      }
    }
    if (!direct_nt_ar.empty()) {
      auto ar_inputs = queryExplicitInputsFast(abs_out, wrapper_name, introspect_ninja,
                                               direct_nt_ar);
      for (const auto& [ar, inps] : ar_inputs) {
        for (const auto& inp : inps) {
          if (isObjectPath(inp)) non_thin_members.insert(inp);
        }
      }
    }
    // Under 1-hop explain runners or --input-dirty-list, archives with dirty member objects may
    // not be listed directly; reuse cached non-thin archive map under `.llvmvm_nolink_cache/`.
    if ((!explain_cmd.empty() || !input_dirty_list_opt.empty()) && !dirty_objs.empty()) {
      std::unordered_set<std::string> dirty_obj_set(dirty_objs.begin(), dirty_objs.end());
      std::unordered_map<std::string, std::vector<std::string>> cached_nt_ar;
      const fs::path nta_cache_path =
          cache_entry_dir.empty() ? fs::path{} : (cache_entry_dir / "non_thin_archives.tsv");
      bool nta_hit = !nta_cache_path.empty() && shadow_cache_hit &&
                     loadNonThinArchivesCache(nta_cache_path, cached_nt_ar);
      if (!nta_hit) {
        std::vector<std::string> candidate_nt_ar;
        for (const auto& ar : collectArchivePathsFromWrapper(wrapper_path)) {
          if (!isSafeRelativeSubpath(fs::path(ar))) continue;
          fs::path ar_path = abs_out / ar;
          if (fs::exists(ar_path, ec) && !isThinArchiveFile(ar_path)) {
            candidate_nt_ar.push_back(ar);
          }
        }
        if (!candidate_nt_ar.empty()) {
          auto ar_inputs = queryExplicitInputsFast(abs_out, wrapper_name, introspect_ninja,
                                                   candidate_nt_ar);
          for (const auto& ar : candidate_nt_ar) {
            std::vector<std::string> members;
            if (auto it = ar_inputs.find(ar); it != ar_inputs.end()) {
              for (const auto& inp : it->second) {
                if (isObjectPath(inp)) members.push_back(inp);
              }
            }
            cached_nt_ar[ar] = std::move(members);
          }
        }
        if (!nta_cache_path.empty()) (void)saveNonThinArchivesCache(nta_cache_path, cached_nt_ar);
      }
      for (const auto& [ar, members] : cached_nt_ar) {
        bool has_dirty = false;
        for (const auto& m : members) {
          if (dirty_obj_set.contains(m)) {
            has_dirty = true;
            break;
          }
        }
        if (has_dirty) {
          if (seen_nt_ar.insert(ar).second) non_thin_archives.push_back(ar);
          for (const auto& m : members) non_thin_members.insert(m);
        }
      }
    }
    split_archive_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ar).count();

    size_t non_test_dirty_count = 0;
    if (has_hot_gtest_filter) {
      for (const auto& obj : dirty_objs) {
        if (!util::isTestRegistrationPath(obj)) ++non_test_dirty_count;
      }
    }
    const bool promote_all_dirty =
        !has_hot_gtest_filter && lazy_threshold > 0 && !dirty_objs.empty() &&
        dirty_objs.size() <= lazy_threshold;
    const bool promote_non_test_dirty =
        has_hot_gtest_filter && lazy_threshold > 0 && non_test_dirty_count > 0 &&
        non_test_dirty_count <= lazy_threshold;
    lazy_threshold_promoted = promote_all_dirty || promote_non_test_dirty;

    std::vector<std::string> hot_objs;
    struct LazyEntry {
      std::string rel_obj;
      std::string source;
    };
    std::vector<LazyEntry> lazy_entries;
    if (promote_all_dirty) {
      hot_objs = dirty_objs;
    } else {
      std::vector<std::string> query_objs;
      if (promote_non_test_dirty) {
        query_objs.reserve(dirty_objs.size() - non_test_dirty_count);
        for (const auto& obj : dirty_objs) {
          if (util::isTestRegistrationPath(obj)) query_objs.push_back(obj);
        }
      } else {
        query_objs = dirty_objs;
      }

      const auto t_src = std::chrono::steady_clock::now();
      auto obj_inputs = query_objs.empty()
                            ? std::unordered_map<std::string, std::vector<std::string>>{}
                            : queryExplicitInputsFast(abs_out, wrapper_name, introspect_ninja,
                                                      query_objs);
      split_source_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_src)
              .count();

      const auto t_ws = std::chrono::steady_clock::now();
      const std::unordered_set<std::string> warmset_objs =
          query_objs.empty() ? std::unordered_set<std::string>{}
                             : loadWarmsetObjPaths(warmset_files, warmset_dirs);
      split_warmset_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ws)
              .count();

      for (const auto& obj : dirty_objs) {
        const bool is_test_reg = util::isTestRegistrationPath(obj);
        bool pattern_match = false;
        for (const auto& pat : hot_patterns) {
          if (util::globMatchPathOrBase(pat, obj)) {
            pattern_match = true;
            break;
          }
        }
        bool gtest_match = false;
        if (is_test_reg && !pattern_match && has_hot_gtest_filter) {
          for (const auto& m : hot_gtest_matchers) {
            if (m.matches(obj)) {
              gtest_match = true;
              break;
            }
          }
        }
        const bool filter_promoted = pattern_match || gtest_match;
        if (filter_promoted) {
          ++hot_filter_promoted;
          hot_objs.push_back(obj);
          continue;
        }
        if (promote_non_test_dirty && !is_test_reg) {
          hot_objs.push_back(obj);
          continue;
        }
        std::string src;
        if (auto it = obj_inputs.find(obj); it != obj_inputs.end() && !it->second.empty()) {
          src = it->second.front();
        }
        int64_t obj_mtime_ns = 0;
        int64_t src_mtime_ns = 0;
        const bool obj_exists = getFileMtimeNs(abs_out / obj, obj_mtime_ns);
        const bool src_newer = !src.empty() && obj_exists &&
                               getFileMtimeNs(abs_out / src, src_mtime_ns) &&
                               src_mtime_ns > obj_mtime_ns;
        const bool is_gen_src = !src.empty() &&
                                (phase1_gen_sources.contains(src) || src.starts_with("gen/"));
        const bool is_hot =
            !obj_exists ||
            warmset_objs.contains(obj) ||
            is_gen_src ||
            src_newer ||
            non_thin_members.contains(obj);
        if (is_hot) {
          hot_objs.push_back(obj);
        } else {
          if (is_test_reg) ++deferred_test_objs;
          lazy_entries.push_back(LazyEntry{obj, std::move(src)});
        }
      }
    }
    hot_objs_count = static_cast<uint64_t>(hot_objs.size());
    lazy_objs_count = static_cast<uint64_t>(lazy_entries.size());
    std::vector<std::string> hot_targets = hot_objs;
    for (const auto& ar : non_thin_archives) hot_targets.push_back(ar);
    for (const auto& ex : dirty_extra_hot) hot_targets.push_back(ex);
    std::sort(hot_targets.begin(), hot_targets.end());
    hot_targets.erase(std::unique(hot_targets.begin(), hot_targets.end()), hot_targets.end());
    lazy_split_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_split)
            .count();

    if (!hot_targets.empty() && !dry_run) {
      const std::string hot_name = "llvmvm_hot_" + safe_name + "_" + pid_str + ".ninja";
      const fs::path hot_path = abs_out / hot_name;
      const std::string hot_phony = "__llvmvm_hot_" + safe_name;
      if (!writeChunkedPhonyWrapper(hot_path, wrapper_name, hot_phony, hot_targets)) {
        return emitError("failed to write D_hot wrapper '" + hot_path.string() + "'");
      }
      temp_files.paths.push_back(hot_path);
      std::string hot_cmd = buildNinjaInvocation(build_cmd, out_dir_str, hot_name, hot_path,
                                                 hot_phony, jobs, false, run_cwd);
      if (!json_output) {
        std::cout << "lazy-dirty Phase 2: building " << hot_objs.size() << " hot obj(s)"
                  << (hot_targets.size() > hot_objs.size()
                          ? (" + " + std::to_string(hot_targets.size() - hot_objs.size()) +
                             " archive/lib target(s)")
                          : "")
                  << ", deferring " << lazy_entries.size()
                  << " cold obj(s) to on-demand VM compile...\n";
      }
      const auto t_build = std::chrono::steady_clock::now();
      std::string hot_out;
      int hrc = json_output ? runShellCommandInDir(run_cwd, hot_cmd, hot_out)
                            : runShellCommandStreaming(run_cwd, hot_cmd);
      build_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_build)
              .count();
      if (!mergeNinjaLogAfterBuild(ninja_log_snap)) {
        return emitError("failed to merge '.ninja_log' after lazy-dirty Phase 2");
      }
      if (hrc != 0) {
        std::string msg = "lazy-dirty D_hot build failed (exit " + std::to_string(hrc) + ")";
        if (!hot_out.empty()) msg += ":\n" + hot_out;
        return emitError(msg);
      }
    } else if (!json_output) {
      std::cout << "lazy-dirty: " << phase1_codegen_count << " codegen, " << hot_objs_count
                << " hot obj(s), " << lazy_objs_count << " deferred obj(s)"
                << (dry_run ? " [dry-run]" : "") << ".\n";
    }

    if (!dry_run) {
      fs::path out_tsv = abs_out / ".llvmvm_dirty_objs.tsv";
      if (lazy_entries.empty()) {
        fs::remove(out_tsv, ec);
        if (!abs_overlay.empty()) fs::remove(abs_overlay / ".llvmvm_dirty_objs.tsv", ec);
      } else {
        std::string tsv;
        tsv.reserve(lazy_entries.size() * 128);
        const std::string ns_str = std::to_string(dirty_since_ns);
        for (const auto& e : lazy_entries) {
          tsv.append(e.rel_obj)
              .append("\t")
              .append(e.source)
              .append("\t")
              .append(out_dir_str)
              .append("\t")
              .append(ns_str)
              .push_back('\n');
        }
        if (!writeDirtyObjsTsvAtomic(out_tsv, tsv)) {
          return emitError("failed to write '" + out_tsv.string() + "'");
        }
        dirty_tsv_path = out_tsv.string();
        if (!abs_overlay.empty()) {
          fs::path ov_tsv = abs_overlay / ".llvmvm_dirty_objs.tsv";
          if (!writeDirtyObjsTsvAtomic(ov_tsv, tsv)) {
            return emitError("failed to write '" + ov_tsv.string() + "'");
          }
        }
      }
    }
  }

  const uint64_t pruned_overlay_files =
      overlay_snaps.empty() ? 0 : pruneRebuiltOverlayFiles(overlay_snaps);

  bool did_reindex = false;
  double reindex_ms = 0.0;
  std::string final_manifest;
  struct TargetReindexResult {
    std::string target;
    std::string manifest_path;
    bool ok = false;
    double reindex_ms = 0.0;
    std::string error;
  };
  std::vector<TargetReindexResult> reindex_results;
  if (reindex && !dry_run) {
    auto indexer = findLlvmvmIndexBinary();
    if (!indexer) {
      return emitError("could not locate 'llvmvm-index' next to llvmvm-ctl or on PATH");
    }
    reindex_results.resize(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
      reindex_results[i].target = targets[i];
      if (!manifest_paths.empty()) {
        reindex_results[i].manifest_path = manifest_paths[i];
      } else {
        const size_t sidx = target_to_sorted_idx[targets[i]];
        std::string base = fs::path(stripDotSlash(meta.target_outputs[sidx])).filename().string();
        reindex_results[i].manifest_path = (abs_out / (base + "-vm.llvmvm.manifest")).string();
      }
    }
    final_manifest = reindex_results.front().manifest_path;

    const auto t_idx_all = std::chrono::steady_clock::now();
    if (!multi_target) {
      auto& rr = reindex_results[0];
      std::string idx_cmd = shellQuote(*indexer);
      if (!full_reindex) idx_cmd += " --incremental";
      idx_cmd += " --ninja-dir " + shellQuote(out_dir_str) +
                 " --target " + shellQuote(rr.target) + " -o " + shellQuote(rr.manifest_path);
      if (!json_output) {
        std::cout << "Re-indexing manifest -> " << rr.manifest_path << "...\n";
      }
      const auto t_idx = std::chrono::steady_clock::now();
      std::string idx_out;
      int irc = json_output ? runShellCommandInDir("", idx_cmd, idx_out)
                            : runShellCommandStreaming("", idx_cmd);
      rr.reindex_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_idx)
              .count();
      rr.ok = (irc == 0);
      if (!rr.ok) {
        std::string msg = "llvmvm-index failed (exit " + std::to_string(irc) + ")";
        if (!idx_out.empty()) msg += ":\n" + idx_out;
        return emitError(msg);
      }
    } else {
      const size_t max_par = (jobs == 1) ? 1 : std::min<size_t>(targets.size(), 4);
      if (!json_output) {
        std::cout << "Re-indexing " << targets.size() << " manifests (concurrency=" << max_par
                  << ")...\n";
      }
      std::atomic<size_t> next_i{0};
      auto idx_worker = [&]() {
        while (true) {
          size_t idx = next_i.fetch_add(1, std::memory_order_relaxed);
          if (idx >= reindex_results.size()) break;
          auto& rr = reindex_results[idx];
          std::string idx_cmd = shellQuote(*indexer);
          if (!full_reindex) idx_cmd += " --incremental";
          idx_cmd += " --ninja-dir " + shellQuote(out_dir_str) +
                     " --target " + shellQuote(rr.target) + " -o " + shellQuote(rr.manifest_path);
          const auto t_idx = std::chrono::steady_clock::now();
          std::string idx_out;
          int irc = runShellCommandInDir("", idx_cmd, idx_out);
          rr.reindex_ms =
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_idx)
                  .count();
          rr.ok = (irc == 0);
          if (!rr.ok) {
            rr.error = "llvmvm-index failed for '" + rr.target + "' (exit " +
                       std::to_string(irc) + ")";
            if (!idx_out.empty()) rr.error += ":\n" + idx_out;
          }
        }
      };
      if (max_par > 1) {
        std::vector<std::thread> threads;
        threads.reserve(max_par);
        for (size_t t = 0; t < max_par; ++t) threads.emplace_back(idx_worker);
        for (auto& th : threads) th.join();
      } else {
        idx_worker();
      }
      for (const auto& rr : reindex_results) {
        if (!rr.ok) return emitError(rr.error);
      }
    }
    reindex_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_idx_all)
            .count();
    did_reindex = true;
  }

  if (json_output) {
    json::Value o = json::Value::object();
    o["ok"] = true;
    o["out_dir"] = out_dir_str;
    o["target"] = primary_target;
    if (multi_target) {
      json::Value::Array ta, oa;
      for (const auto& t : targets) {
        ta.emplace_back(t);
        oa.emplace_back(meta.target_outputs[target_to_sorted_idx[t]]);
      }
      o["targets"] = std::move(ta);
      o["target_outputs"] = std::move(oa);
    }
    o["link_output"] = meta.link_output;
    o["link_rule"] = meta.link_rule;
    o["source_ninja"] = meta.source_ninja;
    o["explicit_inputs"] = meta.explicit_count;
    o["implicit_inputs"] = meta.implicit_count;
    o["solibs"] = meta.solibs_count;
    o["order_only_inputs"] = meta.order_only_count;
    o["skipped_host_generators"] = static_cast<uint64_t>(meta.skipped_names.size());
    json::Value::Array skipped_arr;
    skipped_arr.reserve(meta.skipped_names.size());
    for (const auto& name : meta.skipped_names) skipped_arr.emplace_back(name);
    o["skipped_host_generator_names"] = std::move(skipped_arr);
    o["shadow_ms"] = std::round(shadow_ms * 100.0) / 100.0;
    o["shadow_cache_hit"] = shadow_cache_hit;
    o["pruned_overlay_files"] = pruned_overlay_files;
    o["lazy_dirty"] = lazy_dirty;
    if (lazy_dirty) {
      o["phase1_codegen_targets"] = phase1_codegen_count;
      o["phase1_iters"] = phase1_iters;
      o["restat_unchanged_targets"] = restat_unchanged_count;
      o["dirty_objs_total"] = dirty_objs_total;
      o["hot_objs"] = hot_objs_count;
      o["lazy_objs"] = lazy_objs_count;
      o["hot_filter_promoted"] = hot_filter_promoted;
      o["deferred_test_objs"] = deferred_test_objs;
      o["lazy_threshold_promoted"] = lazy_threshold_promoted;
      o["dirty_objs_tsv"] = dirty_tsv_path;
      o["lazy_phase1_ms"] = std::round(lazy_phase1_ms * 100.0) / 100.0;
      o["p1_explain_ms"] = std::round(p1_explain_ms * 100.0) / 100.0;
      o["p1_build_ms"] = std::round(p1_build_ms * 100.0) / 100.0;
      o["lazy_split_ms"] = std::round(lazy_split_ms * 100.0) / 100.0;
      o["split_archive_ms"] = std::round(split_archive_ms * 100.0) / 100.0;
      o["split_source_ms"] = std::round(split_source_ms * 100.0) / 100.0;
      o["split_warmset_ms"] = std::round(split_warmset_ms * 100.0) / 100.0;
    }
    if (!dirty_list_path.empty()) {
      o["dirty_list_path"] = dirty_list_path;
      o["dirty_list_count"] = dirty_list_count;
    }
    o["dry_run"] = dry_run;
    o["regenerated_ninja"] = regenerated_ninja;
    o["would_regenerate"] = would_regenerate;
    o["regen_ms"] = std::round(regen_ms * 100.0) / 100.0;
    o["regen_check_ms"] = std::round(regen_check_ms * 100.0) / 100.0;
    o["build_ms"] = std::round(build_ms * 100.0) / 100.0;
    o["reindexed"] = did_reindex;
    o["incremental_reindex"] = (did_reindex && !full_reindex);
    o["reindex_ms"] = std::round(reindex_ms * 100.0) / 100.0;
    o["manifest_path"] = final_manifest;
    if (did_reindex && multi_target) {
      json::Value::Array rarr;
      rarr.reserve(reindex_results.size());
      for (const auto& rr : reindex_results) {
        json::Value ro = json::Value::object();
        ro["target"] = rr.target;
        ro["manifest_path"] = rr.manifest_path;
        ro["ok"] = rr.ok;
        ro["reindex_ms"] = std::round(rr.reindex_ms * 100.0) / 100.0;
        rarr.emplace_back(std::move(ro));
      }
      o["reindexes"] = std::move(rarr);
    }
    std::cout << json::dump(o, 2) << "\n";
  } else {
    std::cout << "build-objs OK in " << std::fixed << std::setprecision(1) << build_ms << " ms";
    if (skip_host_generators) {
      std::cout << " (skipped " << meta.skipped_names.size() << " host generator(s) in "
                << shadow_ms << " ms" << (shadow_cache_hit ? ", cache hit" : "") << ")";
    } else if (shadow_cache_hit) {
      std::cout << " (wrapper cache hit in " << shadow_ms << " ms)";
    }
    if (pruned_overlay_files > 0) {
      std::cout << " (pruned " << pruned_overlay_files << " stale overlay file(s))";
    }
    if (regenerated_ninja) std::cout << " (regen in " << regen_ms << " ms)";
    if (did_reindex) std::cout << " (re-indexed in " << reindex_ms << " ms)";
    std::cout << ".\n";
  }
  return 0;
}

bool isStalePchCompilerError(std::string_view stderr_text) {
  return stderr_text.find("has been modified since the precompiled header") != std::string_view::npos ||
         stderr_text.find("malformed or corrupted AST file") != std::string_view::npos ||
         stderr_text.find("malformed or corrupted precompiled file") != std::string_view::npos ||
         stderr_text.find("referenced by AST file") != std::string_view::npos ||
         stderr_text.find("PCH file") != std::string_view::npos ||
         stderr_text.find("was compiled by a different version") != std::string_view::npos ||
         stderr_text.find("module file out of date") != std::string_view::npos;
}

struct SingleCompileResult {
  bool ok = false;
  int exit_code = 0;
  double compile_ms = 0.0;
  double pch_ms = 0.0;
  double body_ms = 0.0;
  std::string pch_status = "off";  // "hit", "miss", "lazy-skip", "off", "skip", "fallback"
  std::string pch_path_used;
  std::string output;
  std::string bitcode_path;
  uint64_t bitcode_bytes = 0;
};

// Canonicalizes a C/C++ include preamble by stripping comments (outside literals),
// leading/trailing horizontal whitespace, and blank lines so sibling files sharing
// identical #include/#if/#define directives reuse a single PCH cache entry.
std::string canonicalizePreambleForKey(std::string_view preamble) {
  std::string out;
  out.reserve(preamble.size());
  bool in_block = false;
  bool in_str = false;
  bool in_chr = false;
  bool prev_continued = false;
  size_t pos = 0;

  while (pos < preamble.size()) {
    size_t nl = preamble.find('\n', pos);
    size_t end = (nl == std::string_view::npos) ? preamble.size() : nl;
    size_t next_pos = (nl == std::string_view::npos) ? preamble.size() : (nl + 1);
    std::string_view line = preamble.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    pos = next_pos;
    if (!prev_continued) {
      in_str = false;
      in_chr = false;
    }
    prev_continued = endsWithUnescapedBackslash(line);

    std::string cleaned;
    cleaned.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i) {
      char c = line[i];
      if (in_block) {
        if (c == '*' && i + 1 < line.size() && line[i + 1] == '/') {
          in_block = false;
          ++i;
          cleaned.push_back(' ');
        }
        continue;
      }
      if (in_str) {
        cleaned.push_back(c);
        if (c == '\\' && i + 1 < line.size()) {
          cleaned.push_back(line[++i]);
        } else if (c == '"') {
          in_str = false;
        }
        continue;
      }
      if (in_chr) {
        cleaned.push_back(c);
        if (c == '\\' && i + 1 < line.size()) {
          cleaned.push_back(line[++i]);
        } else if (c == '\'') {
          in_chr = false;
        }
        continue;
      }
      if (c == '/' && i + 1 < line.size() && line[i + 1] == '/') break;
      if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') {
        in_block = true;
        ++i;
        continue;
      }
      if (c == '"') in_str = true;
      else if (c == '\'') in_chr = true;
      cleaned.push_back(c);
    }

    std::string t = trim(cleaned);
    if (!t.empty()) {
      out.append(t);
      out.push_back('\n');
    }
  }
  return out;
}

bool preambleUsesLocalRelativeInclude(std::string_view canonical_preamble,
                                      const fs::path& src_dir) {
  size_t pos = 0;
  std::error_code ec;
  while (pos < canonical_preamble.size()) {
    size_t nl = canonical_preamble.find('\n', pos);
    size_t end = (nl == std::string_view::npos) ? canonical_preamble.size() : nl;
    std::string_view line = canonical_preamble.substr(pos, end - pos);
    pos = (nl == std::string_view::npos) ? canonical_preamble.size() : (nl + 1);

    if (line.empty() || line[0] != '#') continue;
    size_t i = 1;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (line.substr(i).starts_with("include_next")) i += 12;
    else if (line.substr(i).starts_with("include")) i += 7;
    else continue;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size() || line[i] != '"') continue;
    size_t qend = line.find('"', i + 1);
    if (qend == std::string_view::npos || qend <= i + 1) continue;
    std::string inc(line.substr(i + 1, qend - i - 1));
    if (fs::exists(src_dir / inc, ec)) return true;
  }
  return false;
}

struct PreparedPch {
  bool eligible = false;
  bool is_c = false;
  std::string ext;
  fs::path abs_src;
  std::string src_dir_str;
  std::string flags_joined;
  std::string canonical_preamble;
  PreambleSplit split;
  std::string_view body_view;
  std::string src_content;
  fs::path compiler_abs;
  std::string key;
  fs::path pch_path;
  fs::path dep_path;
  fs::path preamble_path;
  ParsedCompileCmd parsed;
};

PreparedPch prepareLocalPch(const NinjaCompileSpec& spec,
                            const fs::path& source_file,
                            const fs::path& pch_dir,
                            const FastCompileOptions& opts) {
  PreparedPch p;
  p.parsed = buildFastLocalCommand(spec, source_file, opts);
  if (!opts.use_pch || !p.parsed.pch_eligible) return p;

  p.ext = source_file.extension().string();
  p.is_c = (p.ext == ".c");
  const bool is_cpp = (p.ext == ".cc" || p.ext == ".cpp" || p.ext == ".cxx" ||
                       p.ext == ".C" || p.ext == ".c++");
  if (!p.is_c && !is_cpp) return p;

  std::error_code ec;
  p.abs_src = fs::weakly_canonical(source_file, ec);
  if (ec) p.abs_src = fs::absolute(source_file, ec);
  if (!readFileToString(p.abs_src, p.src_content)) return p;

  p.split = splitSourcePreamble(p.src_content);
  if (p.split.include_count < 2 || p.split.end_offset == 0 ||
      p.split.end_offset >= p.src_content.size()) {
    return p;
  }

  std::string_view preamble(p.src_content.data(), p.split.end_offset);
  p.body_view = std::string_view(p.src_content.data() + p.split.end_offset,
                                 p.src_content.size() - p.split.end_offset);
  p.canonical_preamble = canonicalizePreambleForKey(preamble);
  if (p.canonical_preamble.empty()) return p;

  fs::path compiler_path(p.parsed.compiler_unquoted);
  if (compiler_path.is_relative()) {
    if (p.parsed.compiler_unquoted.find('/') != std::string::npos) {
      compiler_path = fs::path(spec.work_dir) / compiler_path;
    } else if (auto on_path = findExecutableOnPath(p.parsed.compiler_unquoted)) {
      compiler_path = *on_path;
    }
  }
  p.compiler_abs = fs::weakly_canonical(compiler_path, ec);
  if (ec) p.compiler_abs = compiler_path;

  p.src_dir_str = p.abs_src.parent_path().string();
  p.flags_joined = joinShellTokens(p.parsed.base_flags);
  const bool has_local_inc =
      preambleUsesLocalRelativeInclude(p.canonical_preamble, p.abs_src.parent_path());

  std::string key_material;
  key_material.reserve(p.flags_joined.size() + p.canonical_preamble.size() + 256);
  key_material.append("llvmvm-pch-v2\0", 14);
  key_material.append(p.compiler_abs.string());
  key_material.push_back('\0');
  key_material.append(spec.work_dir);
  key_material.push_back('\0');
  key_material.append(has_local_inc ? p.src_dir_str : "");
  key_material.push_back('\0');
  key_material.append(p.is_c ? "c" : "c++");
  key_material.push_back('\0');
  key_material.append(p.flags_joined);
  key_material.push_back('\0');
  key_material.append(p.canonical_preamble);
  p.key = sha256Hex(key_material);

  p.pch_path = pch_dir / (p.key + ".pch");
  p.dep_path = pch_dir / (p.key + ".pch.d");
  // Persist the canonical preamble header alongside the .pch because Clang verifies its input
  // header exists on disk when loading `-include-pch`.
  p.preamble_path = pch_dir / (p.key + (p.is_c ? ".pch.h" : ".pch.hh"));
  p.eligible = true;
  return p;
}

bool emitSharedPch(const NinjaCompileSpec& spec,
                   const PreparedPch& p,
                   const std::string& unique_tag,
                   std::string& err_out) {
  std::error_code e2;
  const std::string preamble_tmp = p.preamble_path.string() + "." + unique_tag + ".tmp";
  const std::string pch_tmp = p.pch_path.string() + "." + unique_tag + ".tmp";
  const std::string dep_tmp = p.dep_path.string() + "." + unique_tag + ".tmp";
  auto cleanup = [&]() {
    std::error_code e3;
    fs::remove(preamble_tmp, e3);
    fs::remove(pch_tmp, e3);
    fs::remove(dep_tmp, e3);
  };

  if (!fs::exists(p.preamble_path, e2)) {
    if (!writeStringToFile(preamble_tmp, p.canonical_preamble)) {
      err_out = "failed to write temporary preamble file";
      cleanup();
      return false;
    }
    fs::rename(preamble_tmp, p.preamble_path, e2);
    if (e2) {
      cleanup();
      return false;
    }
  }
  std::string cmd = p.parsed.compiler_tok;
  if (!p.flags_joined.empty()) {
    cmd.push_back(' ');
    cmd.append(p.flags_joined);
  }
  cmd.append(" -iquote ");
  cmd.append(shellQuote(p.src_dir_str));
  cmd.append(p.is_c ? " -x c-header" : " -x c++-header");
  cmd.append(" -Xclang -emit-pch");
  if (!p.is_c) cmd.append(" -fpch-instantiate-templates");
  cmd.append(" -MMD -MF ");
  cmd.append(shellQuote(dep_tmp));
  cmd.append(" -o ");
  cmd.append(shellQuote(pch_tmp));
  cmd.push_back(' ');
  cmd.append(shellQuote(p.preamble_path.string()));

  int rc = runShellCommandInDir(spec.work_dir, cmd, err_out);
  if (rc != 0) {
    cleanup();
    return false;
  }

  fs::rename(dep_tmp, p.dep_path, e2);
  if (e2) {
    cleanup();
    return false;
  }
  fs::rename(pch_tmp, p.pch_path, e2);
  if (e2) {
    cleanup();
    return false;
  }
  return true;
}

SingleCompileResult compileOneLocal(const NinjaCompileSpec& spec,
                                    const fs::path& source_file,
                                    const std::string& temp_out_obj,
                                    const std::string& tmp_dir,
                                    const fs::path& pch_dir,
                                    const FastCompileOptions& opts,
                                    bool allow_parallel_pch_warmup = false) {
  SingleCompileResult res;
  res.bitcode_path = temp_out_obj;
  const auto t0 = std::chrono::steady_clock::now();
  auto finish = [&]() -> SingleCompileResult {
    res.compile_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (res.ok) {
      std::error_code ec;
      res.bitcode_bytes = fs::file_size(temp_out_obj, ec);
    }
    return res;
  };

  PreparedPch p = prepareLocalPch(spec, source_file, pch_dir, opts);
  const std::string direct_cmd = makeDirectCompileCmd(p.parsed, temp_out_obj);

  auto runDirect = [&](const char* status_tag) {
    res.pch_status = status_tag;
    res.exit_code = runShellCommandInDir(spec.work_dir, direct_cmd, res.output);
    res.ok = (res.exit_code == 0);
  };

  if (!opts.use_pch) {
    runDirect("off");
    return finish();
  }
  if (!p.eligible) {
    runDirect("skip");
    return finish();
  }

  std::error_code ec;
  fs::create_directories(pch_dir, ec);
  const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const std::string unique_tag = std::to_string(getpid()) + "-" + std::to_string(seq);
  const fs::path body_tmp = fs::path(tmp_dir) / (unique_tag + ".llvmvm-body" + p.ext);

  auto cleanupBody = [&]() {
    std::error_code e2;
    fs::remove(body_tmp, e2);
  };

  bool was_hit = isPchFresh(p.pch_path, p.dep_path, spec.work_dir, p.compiler_abs, p.parsed.pcm_files);
  if (!was_hit) {
    if (opts.pch_mode == PchMode::Lazy) {
      const fs::path seen_marker = p.pch_path.string() + ".seen";
      if (!fs::exists(seen_marker, ec)) {
        const std::string seen_tmp = seen_marker.string() + "." + unique_tag + ".tmp";
        if (writeStringToFile(seen_tmp, "")) {
          fs::rename(seen_tmp, seen_marker, ec);
          if (ec) fs::remove(seen_tmp, ec);
        }
        const auto tb = std::chrono::steady_clock::now();
        runDirect("lazy-skip");
        res.body_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb)
                .count();
        return finish();
      }
    }
    if (allow_parallel_pch_warmup) {
      bool pch_ok = false;
      std::string pch_err;
      std::thread pch_thread([&]() {
        const auto tp = std::chrono::steady_clock::now();
        pch_ok = emitSharedPch(spec, p, unique_tag, pch_err);
        res.pch_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp)
                .count();
      });
      const auto tb = std::chrono::steady_clock::now();
      runDirect("miss");
      res.body_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb).count();
      pch_thread.join();
      cleanupBody();
      if (pch_ok) {
        res.pch_status = "miss";
        res.pch_path_used = p.pch_path.string();
      } else {
        res.pch_status = "fallback";
      }
      return finish();
    }

    std::string pch_err;
    const auto tp = std::chrono::steady_clock::now();
    const bool pch_ok = emitSharedPch(spec, p, unique_tag, pch_err);
    res.pch_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
    if (!pch_ok) {
      cleanupBody();
      const auto tb = std::chrono::steady_clock::now();
      runDirect("fallback");
      res.body_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb).count();
      return finish();
    }
  } else {
    touchAtimeOnly(p.pch_path);
  }

  // Emit body with `#line <K+1> "<orig>"` so __FILE__/__LINE__ and diagnostics match verbatim.
  const std::string line_file = spec.input_src.empty() ? p.abs_src.string() : spec.input_src;
  std::string body_with_line;
  body_with_line.reserve(p.body_view.size() + line_file.size() + 32);
  body_with_line.append("#line ");
  body_with_line.append(std::to_string(p.split.line_count + 1));
  body_with_line.append(" \"");
  body_with_line.append(escapeCppString(line_file));
  body_with_line.append("\"\n");
  body_with_line.append(p.body_view);
  if (!writeStringToFile(body_tmp, body_with_line)) {
    cleanupBody();
    runDirect("fallback");
    return finish();
  }

  auto makeBodyCmd = [&]() {
    std::string cmd = p.parsed.compiler_tok;
    if (!p.flags_joined.empty()) {
      cmd.push_back(' ');
      cmd.append(p.flags_joined);
    }
    cmd.append(" -iquote ");
    cmd.append(shellQuote(p.src_dir_str));
    cmd.append(" -include-pch ");
    cmd.append(shellQuote(p.pch_path.string()));
    if (!p.is_c) cmd.append(" -fpch-instantiate-templates");
    cmd.append(p.is_c ? " -x c -c " : " -x c++ -c ");
    cmd.append(shellQuote(body_tmp.string()));
    cmd.append(" -o ");
    cmd.append(shellQuote(temp_out_obj));
    return cmd;
  };

  const std::string body_cmd = makeBodyCmd();
  const auto tb = std::chrono::steady_clock::now();
  res.exit_code = runShellCommandInDir(spec.work_dir, body_cmd, res.output);
  res.body_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb).count();
  if (res.exit_code != 0 && was_hit && isStalePchCompilerError(res.output)) {
    std::error_code e2;
    fs::remove(p.pch_path, e2);
    fs::remove(p.dep_path, e2);
    fs::remove(p.preamble_path, e2);
    std::string pch_err;
    if (emitSharedPch(spec, p, unique_tag + "r", pch_err)) {
      was_hit = false;
      res.exit_code = runShellCommandInDir(spec.work_dir, body_cmd, res.output);
    } else {
      cleanupBody();
      runDirect("fallback");
      return finish();
    }
  } else if (res.exit_code != 0 && !was_hit && isStalePchCompilerError(res.output)) {
    cleanupBody();
    runDirect("fallback");
    return finish();
  }

  cleanupBody();
  res.ok = (res.exit_code == 0);
  res.pch_status = was_hit ? "hit" : "miss";
  if (res.ok) res.pch_path_used = p.pch_path.string();
  return finish();
}

// ===========================================================================
// Formatting Helpers
// ===========================================================================

std::string formatTimingsSuffix(const json::Value* res) {
  if (!res || !res->isObject()) return "";
  const auto* tm = res->get("timings_ms");
  if (!tm || !tm->isObject()) return "";

  auto fmt = [](double v) {
    std::ostringstream o;
    o << std::fixed << std::setprecision(1) << v;
    return o.str();
  };
  auto getD = [&](const char* k) -> double {
    if (const auto* v = tm->get(k)) return v->asDouble(0.0);
    return 0.0;
  };

  std::ostringstream oss;
  oss << ", time=" << fmt(getD("total_ms")) << "ms"
      << " (inspect=" << fmt(getD("inspect_ms"))
      << " validate=" << fmt(getD("validate_ms"))
      << " compile=" << fmt(getD("compile_ms"))
      << " commit=" << fmt(getD("commit_ms")) << ")";

  const std::pair<const char*, const char*> sub_keys[] = {
      {"load", "load_ms"},       {"meta", "meta_ms"},
      {"passes", "passes_ms"},   {"codegen", "codegen_ms"},
      {"jitlink", "jitlink_ms"}, {"lookup", "lookup_ms"},
  };
  std::ostringstream sub;
  bool any_sub = false;
  for (const auto& [label, key] : sub_keys) {
    double v = getD(key);
    if (v > 0.0) {
      if (any_sub) sub << ' ';
      sub << label << '=' << fmt(v);
      any_sub = true;
    }
  }
  if (any_sub) oss << " [" << sub.str() << "]";
  return oss.str();
}

// ===========================================================================
// Subcommand Implementations
// ===========================================================================

int cmdPs(const std::vector<std::string>& args) {
  TargetFilter filter;
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (args[i] == "--json") filter.json_output = true;
    else if (args[i] == "-h" || args[i] == "--help") { printUsage(); return 0; }
  }

  auto procs = resolveTargets(filter);
  if (filter.json_output) {
    json::Value arr = json::Value::array();
    for (const auto& p : procs) {
      json::Value o = json::Value::object();
      o["pid"] = p.pid;
      o["ppid"] = p.ppid;
      o["role"] = std::string(processRoleToString(p.role));
      o["session_id"] = p.session_id;
      o["socket_path"] = p.socket_path;
      o["manifest_path"] = p.manifest_path;
      o["cmdline"] = p.cmdline;
      o["loaded_modules"] = p.loaded_modules;
      o["epoch"] = p.epoch;
      o["swaps"] = p.swaps;
      arr.asArrayMut().push_back(std::move(o));
    }
    std::cout << json::dump(arr, 2) << "\n";
    return 0;
  }

  if (procs.empty()) {
    std::cout << "No live llvmvm processes found.\n";
    return 0;
  }

  std::cout << std::left << std::setw(8) << "PID" << std::setw(8) << "PPID"
            << std::setw(12) << "ROLE" << std::setw(8) << "MODS"
            << std::setw(8) << "EPOCH" << std::setw(8) << "SWAPS"
            << std::setw(26) << "SESSION" << "MANIFEST\n";
  for (const auto& p : procs) {
    std::cout << std::left << std::setw(8) << p.pid << std::setw(8) << p.ppid
              << std::setw(12) << processRoleToString(p.role)
              << std::setw(8) << p.loaded_modules << std::setw(8) << p.epoch
              << std::setw(8) << p.swaps << std::setw(26) << p.session_id
              << (p.manifest_path.empty() ? p.cmdline : p.manifest_path) << "\n";
  }
  return 0;
}

int cmdInspect(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string what = "summary";
  std::string query_arg;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {}
    else if (args[i] == "--modules") what = "modules";
    else if (args[i] == "--symbol" && i + 1 < args.size()) { what = "symbol"; query_arg = args[++i]; }
    else if (args[i] == "--metadata" && i + 1 < args.size()) { what = "module"; query_arg = args[++i]; }
    else if (args[i] == "--types") {
      what = "type";
      if (i + 1 < args.size() && !args[i + 1].starts_with("-")) query_arg = args[++i];
    } else if (args[i] == "--deps" && i + 1 < args.size()) { what = "deps"; query_arg = args[++i]; }
    else if (args[i] == "--json") filter.json_output = true;
    else if (!args[i].starts_with("-") && !filter.pid.has_value()) {
      filter.pid = std::stoi(args[i]);
    }
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm process found.\n";
    return 1;
  }
  const auto& target = targets.front();

  json::Value params = json::Value::object();
  params["what"] = what;
  if (what == "symbol" || what == "type") params["name"] = query_arg;
  else if (what == "module") params["id"] = query_arg;
  else if (what == "deps") params["symbol"] = query_arg;

  auto resp = ControlClient::sendRequest(
      target.socket_path, buildRpcRequest(1, "inspect", params), filter.timeout_ms);
  if (!resp.ok()) {
    std::cerr << "Error: " << resp.error().message << "\n";
    return 1;
  }
  auto parsed = json::parse(resp.value());
  if (!parsed.ok()) {
    std::cerr << "Error parsing RPC response: " << parsed.error().message << "\n";
    return 1;
  }
  if (const auto* err = parsed.value().get("error")) {
    std::cerr << "RPC error: " << json::dump(*err, 2) << "\n";
    return 1;
  }
  if (const auto* res = parsed.value().get("result")) {
    std::cout << json::dump(*res, 2) << "\n";
    return 0;
  }
  std::cout << resp.value() << "\n";
  return 0;
}

bool isValidAddressToken(std::string_view s) {
  if (s.empty() || s.front() == '-' || s.front() == '+') return false;
  int base = 10;
  std::string digits(s);
  if (s.starts_with("0x") || s.starts_with("0X")) {
    if (s.size() == 2) return false;
    base = 16;
  }
  char* end = nullptr;
  errno = 0;
  (void)std::strtoull(digits.c_str(), &end, base);
  return errno == 0 && end == digits.c_str() + digits.size();
}

int cmdSymbolize(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::vector<std::string> addresses;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    int pid_val = 0;
    if (a == "--pid" && i + 1 < args.size()) {
      if (!parseIntOpt(args[++i], pid_val) || pid_val <= 0) {
        std::cerr << "Error: invalid --pid value '" << args[i] << "'.\n";
        return 1;
      }
      filter.pid = pid_val;
    } else if (a == "--session" && i + 1 < args.size()) {
      filter.session = args[++i];
    } else if (a == "--control-dir" && i + 1 < args.size()) {
      filter.control_dir = args[++i];
    } else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {
    } else if (a == "--json") {
      filter.json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else if (a.starts_with("-")) {
      std::cerr << "Error: unknown option '" << a << "' for symbolize.\n";
      return 1;
    } else if (!filter.pid.has_value()) {
      if (!parseIntOpt(a, pid_val) || pid_val <= 0) {
        std::cerr << "Error: invalid pid '" << a << "'.\n";
        return 1;
      }
      filter.pid = pid_val;
    } else {
      if (!isValidAddressToken(a)) {
        std::cerr << "Error: invalid address '" << a << "' (expected hex 0x... or decimal uint64).\n";
        return 1;
      }
      addresses.push_back(a);
    }
  }

  if (!filter.pid.has_value()) {
    std::cerr << "Error: symbolize requires <pid> <addr...>.\n";
    return 1;
  }
  if (addresses.empty()) {
    std::cerr << "Error: symbolize requires at least one address.\n";
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm process found.\n";
    return 1;
  }
  const auto& target = targets.front();

  json::Value params = json::Value::object();
  json::Value::Array addrs_arr;
  addrs_arr.reserve(addresses.size());
  for (const auto& addr : addresses) addrs_arr.emplace_back(addr);
  params["addresses"] = std::move(addrs_arr);

  auto resp = ControlClient::sendRequest(
      target.socket_path, buildRpcRequest(1, "symbolize", params), filter.timeout_ms);
  if (!resp.ok()) {
    std::cerr << "Error: " << resp.error().message << "\n";
    return 1;
  }
  auto parsed = json::parse(resp.value());
  if (!parsed.ok()) {
    std::cerr << "Error parsing RPC response: " << parsed.error().message << "\n";
    return 1;
  }
  if (const auto* err = parsed.value().get("error")) {
    std::cerr << "RPC error: " << json::dump(*err, 2) << "\n";
    return 1;
  }
  const auto* res = parsed.value().get("result");
  if (!res) {
    std::cout << resp.value() << "\n";
    return 0;
  }
  if (filter.json_output) {
    std::cout << json::dump(*res, 2) << "\n";
    return 0;
  }

  const auto* frames = res->get("frames");
  if (!frames || !frames->isArray()) {
    std::cout << json::dump(*res, 2) << "\n";
    return 0;
  }
  for (const auto& f : frames->asArray()) {
    const auto* addr_v = f.get("address");
    std::string addr = addr_v ? addr_v->asString() : "";
    if (!addr.starts_with("0x") && !addr.starts_with("0X")) addr = "0x" + addr;
    const auto* found_v = f.get("found");
    if (!found_v || !found_v->asBool()) {
      std::cout << addr << " -> <unknown>\n";
      continue;
    }
    const auto* dem_v = f.get("demangled");
    const auto* sym_v = f.get("symbol");
    std::string name = dem_v ? dem_v->asString() : "";
    if (name.empty() && sym_v) name = sym_v->asString();
    if (name.empty()) name = "<unnamed>";
    const auto* off_v = f.get("offset");
    uint64_t offset = off_v ? off_v->asUint() : 0;
    const auto* mod_v = f.get("module");
    std::string mod = mod_v ? mod_v->asString() : "";
    const auto* gen_v = f.get("generation");
    uint64_t gen = gen_v ? gen_v->asUint() : 0;
    std::cout << addr << " -> " << name << " +0x" << std::hex << offset << std::dec;
    if (!mod.empty()) std::cout << " [" << mod << "]";
    std::cout << " (gen " << gen << ")\n";
  }
  return 0;
}

int cmdWarmsetPreload(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::vector<std::string> warmset_paths;
  bool reload_manifest = false;

  auto addWarmsetPath = [&](const std::string& p) {
    std::error_code ec;
    fs::path abs_p = fs::absolute(p, ec).lexically_normal();
    warmset_paths.push_back(ec ? p : abs_p.string());
  };

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    int pid_val = 0;
    if (a == "--pid" && i + 1 < args.size()) {
      if (!parseIntOpt(args[++i], pid_val) || pid_val <= 0) {
        std::cerr << "Error: invalid --pid value '" << args[i] << "'.\n";
        return 1;
      }
      filter.pid = pid_val;
    } else if (a == "--session" && i + 1 < args.size()) {
      filter.session = args[++i];
    } else if (a == "--control-dir" && i + 1 < args.size()) {
      filter.control_dir = args[++i];
    } else if (a == "--warmset" && i + 1 < args.size()) {
      addWarmsetPath(args[++i]);
    } else if (a.starts_with("--warmset=")) {
      addWarmsetPath(a.substr(10));
    } else if (a == "--reload-manifest") {
      reload_manifest = true;
    } else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {
    } else if (a == "--json") {
      filter.json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else if (a.starts_with("-")) {
      std::cerr << "Error: unknown option '" << a << "' for warmset-preload.\n";
      return 1;
    } else if (!filter.pid.has_value()) {
      if (!parseIntOpt(a, pid_val) || pid_val <= 0) {
        std::cerr << "Error: invalid pid '" << a << "'.\n";
        return 1;
      }
      filter.pid = pid_val;
    } else {
      addWarmsetPath(a);
    }
  }

  if (!filter.pid.has_value()) {
    std::cerr << "Error: warmset-preload requires <pid> <warmset_file...>.\n";
    return 1;
  }
  if (warmset_paths.empty() && !reload_manifest) {
    std::cerr << "Error: warmset-preload requires at least one warmset file path (or --reload-manifest).\n";
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm process found.\n";
    return 1;
  }
  const auto& target = targets.front();

  json::Value params = json::Value::object();
  json::Value::Array paths_arr;
  paths_arr.reserve(warmset_paths.size());
  for (const auto& p : warmset_paths) paths_arr.emplace_back(p);
  params["paths"] = std::move(paths_arr);
  if (reload_manifest) params["reload_manifest"] = true;

  auto resp = ControlClient::sendRequest(
      target.socket_path, buildRpcRequest(1, "preload_warmset", params), filter.timeout_ms);
  if (!resp.ok()) {
    std::cerr << "Error: " << resp.error().message << "\n";
    return 1;
  }
  auto parsed = json::parse(resp.value());
  if (!parsed.ok()) {
    std::cerr << "Error parsing RPC response: " << parsed.error().message << "\n";
    return 1;
  }
  if (const auto* err = parsed.value().get("error")) {
    std::cerr << "RPC error: " << json::dump(*err, 2) << "\n";
    return 1;
  }
  const auto* res = parsed.value().get("result");
  if (!res) {
    std::cout << resp.value() << "\n";
    return 0;
  }
  const bool ok = !res->get("ok") || res->get("ok")->asBool();
  if (filter.json_output) {
    std::cout << json::dump(*res, 2) << "\n";
    return ok ? 0 : 1;
  }
  uint64_t matched = res->get("matched_modules") ? res->get("matched_modules")->asUint() : 0;
  uint64_t mat = res->get("materialized_modules") ? res->get("materialized_modules")->asUint() : 0;
  uint64_t linked = res->get("linked_modules") ? res->get("linked_modules")->asUint() : 0;
  uint64_t upgraded = res->get("upgraded_slots") ? res->get("upgraded_slots")->asUint() : 0;
  double ms = res->get("elapsed_ms") ? res->get("elapsed_ms")->asDouble() : 0.0;
  bool reloaded = res->get("manifest_reloaded") && res->get("manifest_reloaded")->asBool();
  std::cout << "[pid " << target.pid << "] preload_warmset " << (ok ? "OK" : "FAILED")
            << ": matched=" << matched << " materialized=" << mat << " linked=" << linked
            << " upgraded=" << upgraded << (reloaded ? " [manifest reloaded]" : "")
            << " (" << std::fixed << std::setprecision(1) << ms << " ms)\n";
  return ok ? 0 : 1;
}

int cmdSaveWarmset(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string out_path;
  bool has_min_modules = false;
  uint64_t min_modules = 0;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    int tmp_int = 0;
    if (a == "--pid" && i + 1 < args.size()) {
      if (!parseIntOpt(args[++i], tmp_int) || tmp_int <= 0) {
        std::cerr << "Error: invalid --pid value '" << args[i] << "'.\n";
        return 1;
      }
      filter.pid = tmp_int;
    } else if (a == "--session" && i + 1 < args.size()) {
      filter.session = args[++i];
    } else if (a == "--control-dir" && i + 1 < args.size()) {
      filter.control_dir = args[++i];
    } else if (a == "--min-modules" && i + 1 < args.size()) {
      if (!parseIntOpt(args[++i], tmp_int) || tmp_int < 0) {
        std::cerr << "Error: invalid --min-modules value '" << args[i] << "'.\n";
        return 1;
      }
      min_modules = static_cast<uint64_t>(tmp_int);
      has_min_modules = true;
    } else if (a.starts_with("--min-modules=")) {
      if (!parseIntOpt(a.substr(14), tmp_int) || tmp_int < 0) {
        std::cerr << "Error: invalid --min-modules value '" << a.substr(14) << "'.\n";
        return 1;
      }
      min_modules = static_cast<uint64_t>(tmp_int);
      has_min_modules = true;
    } else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {
    } else if (a == "--json") {
      filter.json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else if (a.starts_with("-")) {
      std::cerr << "Error: unknown option '" << a << "' for save-warmset.\n";
      return 1;
    } else if (!filter.pid.has_value()) {
      if (!parseIntOpt(a, tmp_int) || tmp_int <= 0) {
        std::cerr << "Error: invalid pid '" << a << "'.\n";
        return 1;
      }
      filter.pid = tmp_int;
    } else if (out_path.empty()) {
      std::error_code ec;
      fs::path abs_p = fs::absolute(a, ec).lexically_normal();
      out_path = ec ? a : abs_p.string();
    } else {
      std::cerr << "Error: unexpected extra argument '" << a << "' for save-warmset.\n";
      return 1;
    }
  }

  if (!filter.pid.has_value() || out_path.empty()) {
    std::cerr << "Error: save-warmset requires <pid> <path>.\n";
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm process found.\n";
    return 1;
  }
  const auto& target = targets.front();

  json::Value params = json::Value::object();
  params["path"] = out_path;
  if (has_min_modules) params["min_modules"] = min_modules;

  auto resp = ControlClient::sendRequest(
      target.socket_path, buildRpcRequest(1, "save_warmset", params), filter.timeout_ms);
  if (!resp.ok()) {
    std::cerr << "Error: " << resp.error().message << "\n";
    return 1;
  }
  auto parsed = json::parse(resp.value());
  if (!parsed.ok()) {
    std::cerr << "Error parsing RPC response: " << parsed.error().message << "\n";
    return 1;
  }
  if (const auto* err = parsed.value().get("error")) {
    std::cerr << "RPC error: " << json::dump(*err, 2) << "\n";
    return 1;
  }
  const auto* res = parsed.value().get("result");
  if (!res) {
    std::cout << resp.value() << "\n";
    return 0;
  }
  const bool ok = !res->get("ok") || res->get("ok")->asBool();
  if (filter.json_output) {
    std::cout << json::dump(*res, 2) << "\n";
    return ok ? 0 : 1;
  }
  uint64_t mods = res->get("modules") ? res->get("modules")->asUint() : 0;
  uint64_t syms = res->get("symbols") ? res->get("symbols")->asUint() : 0;
  bool saved_flag = !res->get("saved") || res->get("saved")->asBool();
  double ms = res->get("elapsed_ms") ? res->get("elapsed_ms")->asDouble() : 0.0;
  std::string saved = (res->get("path") && res->get("path")->isString())
                          ? res->get("path")->asString()
                          : out_path;
  std::cout << "[pid " << target.pid << "] save_warmset " << (ok ? "OK" : "FAILED")
            << ": modules=" << mods << " symbols=" << syms << " -> " << saved
            << (saved_flag ? "" : " [skipped: below min-modules]")
            << " (" << std::fixed << std::setprecision(1) << ms << " ms)\n";
  return ok ? 0 : 1;
}

int cmdMergeWarmsets(const std::vector<std::string>& args) {
  bool json_output = false;
  std::vector<std::string> positional;

  for (const auto& a : args) {
    if (a == "--json") {
      json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else if (a.starts_with("-")) {
      std::cerr << "Error: unknown option '" << a << "' for merge-warmsets.\n";
      return 1;
    } else {
      positional.push_back(a);
    }
  }

  auto emitError = [&](const std::string& msg) -> int {
    if (json_output) {
      json::Value o = json::Value::object();
      o["ok"] = false;
      o["error"] = msg;
      std::cout << json::dump(o, 2) << "\n";
    } else {
      std::cerr << "Error: " << msg << "\n";
    }
    return 1;
  };

  if (positional.size() < 2) {
    return emitError("merge-warmsets requires <out.warmset> <in1.warmset | dir> [...].");
  }

  const auto t0 = std::chrono::steady_clock::now();
  const fs::path out_path(positional[0]);
  std::vector<std::string> input_files;
  std::error_code ec;

  for (size_t i = 1; i < positional.size(); ++i) {
    fs::path p(positional[i]);
    if (fs::is_directory(p, ec)) {
      std::vector<std::string> dir_files;
      for (const auto& entry : fs::directory_iterator(p, ec)) {
        if (ec) break;
        std::error_code fec;
        if (!entry.is_regular_file(fec)) continue;
        std::string fname = entry.path().filename().string();
        if (fname.empty() || fname[0] == '.' || !fname.ends_with(".warmset")) continue;
        dir_files.push_back(entry.path().string());
      }
      std::sort(dir_files.begin(), dir_files.end());
      input_files.insert(input_files.end(), dir_files.begin(), dir_files.end());
    } else if (fs::is_regular_file(p, ec)) {
      input_files.push_back(p.string());
    } else {
      return emitError("warmset input not found: '" + positional[i] + "'");
    }
  }

  if (input_files.empty()) {
    return emitError("no *.warmset input files found.");
  }

  std::vector<std::string> merged_modules;
  std::vector<std::string> merged_symbols;
  std::unordered_set<std::string> seen_modules;
  std::unordered_set<std::string> seen_symbols;
  uint64_t dup_modules = 0;
  uint64_t dup_symbols = 0;

  for (const auto& path : input_files) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return emitError("failed to open warmset file '" + path + "'");
    bool saw_header = false;
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      if (!saw_header) {
        if (line != "LLVMWS01") {
          return emitError("invalid warmset header in '" + path + "' (expected LLVMWS01)");
        }
        saw_header = true;
      } else if (line.size() > 2 && line.starts_with("M ")) {
        std::string id = line.substr(2);
        if (seen_modules.insert(id).second) merged_modules.push_back(std::move(id));
        else ++dup_modules;
      } else if (line.size() > 2 && line.starts_with("S ")) {
        std::string sym = line.substr(2);
        if (seen_symbols.insert(sym).second) merged_symbols.push_back(std::move(sym));
        else ++dup_symbols;
      }
    }
    if (in.bad()) return emitError("failed reading warmset file '" + path + "'");
    if (!saw_header) return emitError("empty warmset file '" + path + "'");
  }

  if (out_path.has_parent_path()) {
    fs::create_directories(out_path.parent_path(), ec);
    if (ec) {
      return emitError("failed to create output directory '" + out_path.parent_path().string() +
                       "': " + ec.message());
    }
  }

  const std::string tmp_path = out_path.string() + ".tmp." + std::to_string(getpid());
  std::string payload;
  payload.reserve(16 + (merged_modules.size() + merged_symbols.size()) * 48);
  payload.append("LLVMWS01\n");
  for (const auto& id : merged_modules) payload.append("M ").append(id).push_back('\n');
  for (const auto& sym : merged_symbols) payload.append("S ").append(sym).push_back('\n');

  if (!writeStringToFile(tmp_path, payload)) {
    fs::remove(tmp_path, ec);
    return emitError("failed to write temporary warmset file '" + tmp_path + "'");
  }
  fs::rename(tmp_path, out_path, ec);
  if (ec) {
    fs::remove(tmp_path, ec);
    return emitError("failed to publish warmset file '" + out_path.string() +
                     "': " + ec.message());
  }

  const double elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  if (json_output) {
    json::Value o = json::Value::object();
    o["ok"] = true;
    o["output"] = out_path.string();
    o["input_files"] = static_cast<uint64_t>(input_files.size());
    o["modules"] = static_cast<uint64_t>(merged_modules.size());
    o["symbols"] = static_cast<uint64_t>(merged_symbols.size());
    o["duplicate_modules"] = dup_modules;
    o["duplicate_symbols"] = dup_symbols;
    o["elapsed_ms"] = std::round(elapsed_ms * 100.0) / 100.0;
    std::cout << json::dump(o, 2) << "\n";
  } else {
    std::cout << "Merged " << input_files.size() << " warmset file(s) -> " << out_path.string()
              << " (" << merged_modules.size() << " modules, " << merged_symbols.size()
              << " symbols; deduped " << dup_modules << " modules, " << dup_symbols
              << " symbols in " << std::fixed << std::setprecision(1) << elapsed_ms << " ms).\n";
  }
  return 0;
}

bool dispatchSwapAgainstTargets(const std::vector<ProcessDescriptor>& targets,
                                const std::vector<SwapModuleInput>& inputs,
                                const SwapRpcOptions& opts,
                                bool emit_text,
                                json::Value& results_arr_out) {
  results_arr_out = json::Value::array();
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm processes found.\n";
    return false;
  }

  json::Value mods_arr = json::Value::array();
  for (const auto& in : inputs) {
    json::Value m = json::Value::object();
    if (!in.module_id.empty()) m["module_id"] = in.module_id;
    m["bitcode_path"] = in.bitcode_path;
    m["sub_module_index"] = in.sub_module_index;
    m["pin_sub_module"] = in.pin_sub_module;
    mods_arr.asArrayMut().push_back(std::move(m));
  }
  json::Value params = json::Value::object();
  params["modules"] = std::move(mods_arr);
  params["allow_state_reset"] = opts.allow_state_reset;
  params["force_breaking"] = opts.force_breaking;
  params["parallel_compile"] = opts.parallel_compile;
  if (opts.tier_opt.has_value()) params["tier"] = *opts.tier_opt;
  if (opts.codegen_opt_level.has_value()) params["codegen_opt_level"] = *opts.codegen_opt_level;

  const std::string req = buildRpcRequest(1, "swap", params);

  std::vector<std::optional<Result<std::string>>> responses(targets.size());
  if (targets.size() > 1) {
    std::vector<std::thread> threads;
    threads.reserve(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
      threads.emplace_back([&, i]() {
        responses[i].emplace(
            ControlClient::sendRequest(targets[i].socket_path, req, opts.timeout_ms));
      });
    }
    for (auto& th : threads) th.join();
  } else {
    responses[0].emplace(
        ControlClient::sendRequest(targets[0].socket_path, req, opts.timeout_ms));
  }

  bool all_ok = true;
  for (size_t i = 0; i < targets.size(); ++i) {
    const auto& t = targets[i];
    const auto& resp = *responses[i];
    if (!resp.ok()) {
      all_ok = false;
      json::Value r = json::Value::object();
      r["pid"] = t.pid;
      r["role"] = std::string(processRoleToString(t.role));
      r["ok"] = false;
      r["error"] = resp.error().message;
      results_arr_out.asArrayMut().push_back(std::move(r));
      if (emit_text) {
        std::cerr << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] RPC failed: " << resp.error().message << "\n";
      }
      continue;
    }

    auto parsed = json::parse(resp.value());
    if (!parsed.ok() || !parsed.value().isObject()) {
      all_ok = false;
      json::Value r = json::Value::object();
      r["pid"] = t.pid;
      r["role"] = std::string(processRoleToString(t.role));
      r["ok"] = false;
      r["error"] = "invalid JSON response";
      results_arr_out.asArrayMut().push_back(std::move(r));
      if (emit_text) {
        std::cerr << "[pid " << t.pid << "] invalid JSON response\n";
      }
      continue;
    }
    if (const auto* err = parsed.value().get("error")) {
      all_ok = false;
      json::Value r = json::Value::object();
      r["pid"] = t.pid;
      r["role"] = std::string(processRoleToString(t.role));
      r["ok"] = false;
      r["error"] = *err;
      results_arr_out.asArrayMut().push_back(std::move(r));
      if (emit_text) {
        std::cerr << "[pid " << t.pid << "] error: " << json::dump(*err) << "\n";
      }
      continue;
    }

    const auto* res = parsed.value().get("result");
    const bool ok = res && res->get("ok") && res->get("ok")->asBool();
    if (!ok) all_ok = false;

    json::Value r = res ? *res : json::Value::object();
    r["pid"] = t.pid;
    r["role"] = std::string(processRoleToString(t.role));
    results_arr_out.asArrayMut().push_back(std::move(r));

    if (emit_text) {
      const std::string timings_str = formatTimingsSuffix(res);
      if (ok) {
        uint64_t ep = res->get("new_epoch") ? res->get("new_epoch")->asUint() : 0;
        size_t nsyms =
            res->get("swapped_symbols") ? res->get("swapped_symbols")->asArray().size() : 0;
        std::string mods_str;
        if (const auto* sm = res->get("swapped_modules"); sm && sm->isArray()) {
          for (size_t k = 0; k < sm->asArray().size(); ++k) {
            if (k > 0) mods_str += ",";
            mods_str += sm->asArray()[k].asString();
          }
        }
        std::cout << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] swap OK: epoch=" << ep << ", symbols=" << nsyms
                  << (mods_str.empty() ? "" : (", modules=" + mods_str))
                  << timings_str << "\n";
      } else {
        std::string msg = (res && res->get("error_message"))
                              ? res->get("error_message")->asString()
                              : "swap rejected";
        std::cerr << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] swap REJECTED: " << msg << timings_str << "\n";
      }
      if (res && res->get("diagnostics") && res->get("diagnostics")->isArray()) {
        for (const auto& d : res->get("diagnostics")->asArray()) {
          std::string sev = d.get("severity") ? d.get("severity")->asString() : "info";
          std::string cat = d.get("category") ? d.get("category")->asString() : "";
          std::string detail = d.get("detail") ? d.get("detail")->asString() : "";
          std::ostream& os = (sev == "breaking") ? std::cerr : std::cout;
          os << "  [" << sev << ":" << cat << "] " << detail << "\n";
        }
      }
    }
  }
  return all_ok;
}

int executeSwapAgainstTargets(const std::vector<ProcessDescriptor>& targets,
                              const std::vector<SwapModuleInput>& inputs,
                              const SwapRpcOptions& opts,
                              bool json_output) {
  json::Value results_arr;
  bool ok = dispatchSwapAgainstTargets(targets, inputs, opts, /*emit_text=*/!json_output,
                                       results_arr);
  if (json_output) {
    std::cout << json::dump(results_arr, 2) << "\n";
  }
  return ok ? 0 : 1;
}

int cmdSwap(const std::vector<std::string>& args) {
  TargetFilter filter;
  SwapRpcOptions rpc_opts;
  std::vector<std::string> module_ids;
  uint32_t sub_mod = 0;
  bool pin_sub_mod = false;
  std::vector<std::string> files;

  for (size_t i = 0; i < args.size(); ++i) {
    int tmp_int = 0;
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (args[i] == "--module" && i + 1 < args.size()) module_ids.push_back(args[++i]);
    else if (args[i] == "--sub-module" && i + 1 < args.size()) {
      sub_mod = static_cast<uint32_t>(std::stoul(args[++i]));
      pin_sub_mod = true;
    } else if (args[i] == "--tier" && i + 1 < args.size()) {
      rpc_opts.tier_opt = std::stoi(args[++i]);
    } else if (parseKeyValIntFlag(args, i, "--codegen-opt", tmp_int)) {
      rpc_opts.codegen_opt_level = tmp_int;
    } else if (args[i] == "--no-parallel") {
      rpc_opts.parallel_compile = false;
    } else if (parseKeyValIntFlag(args, i, "--timeout", rpc_opts.timeout_ms)) {
    } else if (args[i] == "--allow-state-reset") {
      rpc_opts.allow_state_reset = true;
    } else if (args[i] == "--force-breaking") {
      rpc_opts.force_breaking = true;
    } else if (args[i] == "--json") {
      filter.json_output = true;
    } else if (args[i] == "-h" || args[i] == "--help") {
      printUsage();
      return 0;
    } else if (!args[i].starts_with("-")) {
      files.push_back(args[i]);
    }
  }

  if (files.empty()) {
    std::cerr << "Error: swap requires at least one bitcode/IR file (.o/.bc/.ll).\n";
    return 1;
  }
  if (!module_ids.empty() && module_ids.size() != files.size()) {
    std::cerr << "Error: --module was passed " << module_ids.size() << " time(s) for "
              << files.size() << " file(s); specify --module once per file or omit it.\n";
    return 1;
  }

  std::vector<SwapModuleInput> inputs;
  inputs.reserve(files.size());
  for (size_t i = 0; i < files.size(); ++i) {
    std::error_code ec;
    fs::path abs_p = fs::absolute(files[i], ec);
    if (!fs::exists(abs_p, ec)) {
      std::cerr << "Error: file not found: " << files[i] << "\n";
      return 1;
    }
    SwapModuleInput in;
    in.bitcode_path = abs_p.string();
    in.sub_module_index = sub_mod;
    in.pin_sub_module = pin_sub_mod;
    if (!module_ids.empty()) in.module_id = module_ids[i];
    inputs.push_back(std::move(in));
  }

  auto targets = resolveTargets(filter);
  return executeSwapAgainstTargets(targets, inputs, rpc_opts, filter.json_output);
}

// Parses flags shared by `compile` and `compile-and-swap`.
// Returns: 1 if consumed, 0 if unrecognized, -1 on invalid value (error printed to stderr).
int parseCommonCompileFlag(const std::vector<std::string>& args,
                           size_t& i,
                           FastCompileOptions& comp_opts,
                           bool* user_set_split_lto = nullptr) {
  int tmp_int = 0;
  const std::string& a = args[i];
  if (a == "--local") {
    comp_opts.mode = BuildMode::Local;
    return 1;
  }
  if (a == "--ninja") {
    comp_opts.mode = BuildMode::Ninja;
    return 1;
  }
  if (a == "--build-cmd" && i + 1 < args.size()) {
    comp_opts.mode = BuildMode::CustomCmd;
    comp_opts.build_cmd = args[++i];
    return 1;
  }
  if (a.starts_with("--build-cmd=")) {
    comp_opts.mode = BuildMode::CustomCmd;
    comp_opts.build_cmd = a.substr(12);
    return 1;
  }
  if (parseKeyValIntFlag(args, i, "--jobs", tmp_int) ||
      parseKeyValIntFlag(args, i, "-j", tmp_int)) {
    if (tmp_int > 0) comp_opts.jobs = static_cast<size_t>(tmp_int);
    return 1;
  }
  if (a.size() > 2 && a.starts_with("-j") && parseIntOpt(a.substr(2), tmp_int)) {
    if (tmp_int > 0) comp_opts.jobs = static_cast<size_t>(tmp_int);
    return 1;
  }
  if (parseKeyValIntFlag(args, i, "--opt", tmp_int)) {
    if (tmp_int < 0 || tmp_int > 3) {
      std::cerr << "Error: --opt must be 0, 1, 2, or 3.\n";
      return -1;
    }
    comp_opts.opt_level = tmp_int;
    return 1;
  }
  if (a == "--no-debug") {
    comp_opts.strip_debug = true;
    return 1;
  }
  if (a == "--keep-debug") {
    comp_opts.strip_debug = false;
    return 1;
  }
  if (a == "--keep-plugins") {
    comp_opts.strip_plugins = false;
    return 1;
  }
  if (a == "--no-split-lto") {
    comp_opts.strip_split_lto = true;
    if (user_set_split_lto) *user_set_split_lto = true;
    return 1;
  }
  if (a == "--keep-split-lto") {
    comp_opts.strip_split_lto = false;
    if (user_set_split_lto) *user_set_split_lto = true;
    return 1;
  }
  if (a == "--keep-sanitizers") {
    comp_opts.strip_sanitizers = false;
    return 1;
  }
  if (a == "--keep-warnings") {
    comp_opts.suppress_warnings = false;
    return 1;
  }
  if (a == "--pch") {
    comp_opts.use_pch = true;
    comp_opts.pch_mode = PchMode::On;
    comp_opts.pch_mode_explicit = true;
    return 1;
  }
  if (a == "--no-pch") {
    comp_opts.use_pch = false;
    comp_opts.pch_mode = PchMode::Off;
    comp_opts.pch_mode_explicit = true;
    return 1;
  }
  if (a == "--pch-mode" && i + 1 < args.size()) {
    PchMode m = PchMode::Auto;
    if (!parsePchModeValue(args[++i], m)) {
      std::cerr << "Error: --pch-mode must be auto, on, off, or lazy.\n";
      return -1;
    }
    comp_opts.pch_mode = m;
    comp_opts.use_pch = (m != PchMode::Off);
    comp_opts.pch_mode_explicit = true;
    return 1;
  }
  if (a.starts_with("--pch-mode=")) {
    PchMode m = PchMode::Auto;
    if (!parsePchModeValue(a.substr(11), m)) {
      std::cerr << "Error: --pch-mode must be auto, on, off, or lazy.\n";
      return -1;
    }
    comp_opts.pch_mode = m;
    comp_opts.use_pch = (m != PchMode::Off);
    comp_opts.pch_mode_explicit = true;
    return 1;
  }
  if (a == "--pch-dir" && i + 1 < args.size()) {
    comp_opts.pch_dir = args[++i];
    return 1;
  }
  if (a == "--extra-flag" && i + 1 < args.size()) {
    comp_opts.extra_flags.push_back(args[++i]);
    return 1;
  }
  return 0;
}

enum class CompileDestMode {
  TempSnapshot = 0,  // /tmp/llvmvm-hotswap-<uid>/... (for live compile-and-swap)
  InPlace = 1,       // Atomic same-dir temp+rename over <out_dir>/<orig_out_obj>
  OutObjDir = 2,     // Atomic same-dir temp+rename under --out-obj-dir
  OverlayDir = 3,    // Atomic same-dir temp+rename under <overlay_dir>/<orig_out_obj>
};

struct BatchCompileResult {
  bool ok = false;
  std::string mode_name;
  std::string abs_out_dir;
  double compile_ms = 0.0;
  std::string error_message;
  std::vector<NinjaCompileSpec> specs;
  std::vector<std::string> output_objs;
  json::Value files_json = json::Value::array();
};

BatchCompileResult compileBatch(const fs::path& out_dir,
                                const std::vector<std::string>& source_files,
                                const FastCompileOptions& comp_opts,
                                CompileDestMode dest_mode,
                                const fs::path& out_obj_dir,
                                bool quiet_stdout) {
  BatchCompileResult out;
  FastCompileOptions eff_opts = comp_opts;
  applyPchModeFromEnv(eff_opts);
  out.mode_name = (eff_opts.mode == BuildMode::Ninja)
                      ? "ninja"
                      : ((comp_opts.mode == BuildMode::CustomCmd) ? "build-cmd" : "local");

  NinjaRuleCache cache;
  if (Error init_err = cache.init(out_dir); !init_err.ok()) {
    out.error_message = init_err.message;
    return out;
  }
  out.abs_out_dir = cache.abs_out.string();

  const std::string tmp_dir =
      "/tmp/llvmvm-hotswap-" + std::to_string(static_cast<unsigned long>(getuid()));
  std::error_code ec;
  fs::create_directories(tmp_dir, ec);
  const auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();

  fs::path abs_out_obj_dir;
  if (dest_mode == CompileDestMode::OutObjDir || dest_mode == CompileDestMode::OverlayDir) {
    abs_out_obj_dir = fs::absolute(out_obj_dir, ec).lexically_normal();
    fs::create_directories(abs_out_obj_dir, ec);
    if (ec) {
      const char* flag_name =
          (dest_mode == CompileDestMode::OverlayDir) ? "--overlay-dir" : "--out-obj-dir";
      out.error_message = std::string("failed to create ") + flag_name + " '" +
                          abs_out_obj_dir.string() + "': " + ec.message();
      return out;
    }
  }

  const size_t n = source_files.size();
  out.specs.resize(n);
  out.output_objs.resize(n);
  std::vector<std::string> stage_objs(n);
  const bool use_atomic_rename = (dest_mode != CompileDestMode::TempSnapshot);

  for (size_t i = 0; i < n; ++i) {
    std::string stem = fs::path(source_files[i]).stem().string();
    std::string temp_snap = tmp_dir + "/" + stem + "-" + std::to_string(getpid()) + "-" +
                            std::to_string(ts) + "-" + std::to_string(i) + ".o";
    auto spec_res = findCompileCommand(cache, source_files[i], temp_snap);
    if (!spec_res.ok()) {
      out.error_message = spec_res.error().message;
      return out;
    }
    out.specs[i] = std::move(spec_res.value());

    if (dest_mode == CompileDestMode::TempSnapshot) {
      out.output_objs[i] = temp_snap;
      stage_objs[i] = temp_snap;
    } else if (dest_mode == CompileDestMode::InPlace) {
      if (out.specs[i].orig_out_obj.empty()) {
        out.error_message = "could not determine object output path for '" + source_files[i] + "'";
        return out;
      }
      fs::path target(out.specs[i].orig_out_obj);
      if (target.is_relative()) target = cache.abs_out / target;
      target = target.lexically_normal();
      fs::create_directories(target.parent_path(), ec);
      out.output_objs[i] = target.string();
      // Place staging file in the exact same directory so rename() is atomic (no EXDEV).
      stage_objs[i] = out.output_objs[i] + ".llvmvm-tmp." + std::to_string(getpid()) + "." +
                      std::to_string(i);
    } else if (dest_mode == CompileDestMode::OverlayDir) {
      fs::path rel_out(out.specs[i].orig_out_obj);
      if (!isSafeRelativeSubpath(rel_out)) {
        out.error_message = "could not determine safe relative object path for '" +
                            source_files[i] + "' under --overlay-dir";
        return out;
      }
      fs::path target = (abs_out_obj_dir / rel_out).lexically_normal();
      fs::create_directories(target.parent_path(), ec);
      out.output_objs[i] = target.string();
      stage_objs[i] = out.output_objs[i] + ".llvmvm-tmp." + std::to_string(getpid()) + "." +
                      std::to_string(i);
    } else {
      fs::path rel_out(out.specs[i].orig_out_obj);
      fs::path target;
      if (isSafeRelativeSubpath(rel_out)) {
        target = abs_out_obj_dir / rel_out;
      } else {
        target = abs_out_obj_dir /
                 (n == 1 ? (stem + ".o") : (stem + "-" + std::to_string(i) + ".o"));
      }
      target = target.lexically_normal();
      fs::create_directories(target.parent_path(), ec);
      out.output_objs[i] = target.string();
      stage_objs[i] = out.output_objs[i] + ".llvmvm-tmp." + std::to_string(getpid()) + "." +
                      std::to_string(i);
    }
  }

  auto cleanupStaged = [&]() {
    if (!use_atomic_rename) return;
    std::error_code e2;
    for (const auto& s : stage_objs) {
      if (!s.empty()) fs::remove(s, e2);
    }
  };

  const auto t_compile_start = std::chrono::steady_clock::now();

  if (eff_opts.mode == BuildMode::Local) {
    const fs::path pch_dir = resolvePchCacheDir(eff_opts);
    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t nthreads =
        std::min<size_t>(n, eff_opts.jobs > 0 ? eff_opts.jobs : hw);
    bool parallel_pch_warmup = (hw >= 8 && n <= 4 && nthreads * 2 <= hw);
    if (const char* env_pw = std::getenv("LLVMVM_PCH_PARALLEL_WARMUP"); env_pw && *env_pw) {
      parallel_pch_warmup = (std::string_view(env_pw) != "0");
    }

    if (!quiet_stdout) {
      const char* pch_label = !eff_opts.use_pch
                                  ? "off"
                                  : (eff_opts.pch_mode == PchMode::Lazy ? "lazy" : "on");
      std::cout << "Recompiling " << n << " file(s) locally (jobs=" << nthreads
                << ", pch=" << pch_label
                << ", split-lto=" << (eff_opts.strip_split_lto ? "off" : "keep") << ")...\n";
    }

    std::vector<SingleCompileResult> comp_results(n);
    if (nthreads > 1) {
      std::atomic<size_t> next_idx{0};
      std::vector<std::thread> workers;
      workers.reserve(nthreads);
      for (size_t t = 0; t < nthreads; ++t) {
        workers.emplace_back([&]() {
          while (true) {
            size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
            if (idx >= n) break;
            comp_results[idx] = compileOneLocal(
                out.specs[idx], source_files[idx], stage_objs[idx], tmp_dir, pch_dir, eff_opts,
                parallel_pch_warmup);
          }
        });
      }
      for (auto& w : workers) w.join();
    } else {
      for (size_t i = 0; i < n; ++i) {
        comp_results[i] = compileOneLocal(
            out.specs[i], source_files[i], stage_objs[i], tmp_dir, pch_dir, eff_opts,
            parallel_pch_warmup);
      }
    }

    out.compile_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t_compile_start)
                         .count();

    bool any_failed = false;
    std::string first_err;
    std::unordered_set<std::string> protected_pchs;
    for (size_t i = 0; i < n; ++i) {
      const auto& cr = comp_results[i];
      if (!cr.pch_path_used.empty()) protected_pchs.insert(cr.pch_path_used);
      if (!cr.ok) {
        any_failed = true;
        std::string msg = "Compilation of '" + source_files[i] + "' failed (exit " +
                          std::to_string(cr.exit_code) + "):\n" + cr.output;
        if (first_err.empty()) first_err = msg;
        if (!quiet_stdout) std::cerr << msg << "\n";
      } else if (!quiet_stdout) {
        std::cout << "  [ok] " << source_files[i] << " (" << std::fixed << std::setprecision(1)
                  << cr.compile_ms << " ms, " << (cr.bitcode_bytes / 1024) << " KB, pch="
                  << cr.pch_status;
        if (cr.pch_ms > 0.0) {
          std::cout << " [pch=" << cr.pch_ms << "ms tu=" << cr.body_ms << "ms]";
        }
        std::cout << ")\n";
      }
      json::Value fj = json::Value::object();
      fj["source"] = source_files[i];
      if (!out.specs[i].orig_out_obj.empty()) fj["target"] = out.specs[i].orig_out_obj;
      fj["output_path"] = out.output_objs[i];
      fj["bitcode_path"] = out.output_objs[i];
      fj["ok"] = cr.ok;
      fj["compile_ms"] = std::round(cr.compile_ms * 100.0) / 100.0;
      if (cr.pch_ms > 0.0) fj["pch_ms"] = std::round(cr.pch_ms * 100.0) / 100.0;
      if (cr.body_ms > 0.0) fj["body_ms"] = std::round(cr.body_ms * 100.0) / 100.0;
      fj["bitcode_bytes"] = cr.bitcode_bytes;
      fj["pch"] = cr.pch_status;
      out.files_json.asArrayMut().push_back(std::move(fj));
    }

    if (eff_opts.use_pch && !protected_pchs.empty()) {
      evictPchCacheIfNeeded(pch_dir, protected_pchs);
    }

    if (any_failed) {
      cleanupStaged();
      out.error_message = std::move(first_err);
      return out;
    }

    // Only publish staged objects after every file in the batch succeeds.
    if (use_atomic_rename) {
      for (size_t i = 0; i < n; ++i) {
        std::error_code e2;
        fs::rename(stage_objs[i], out.output_objs[i], e2);
        if (e2) {
          cleanupStaged();
          out.error_message = "failed to publish object '" + out.output_objs[i] + "': " +
                              e2.message();
          return out;
        }
      }
    }

    out.compile_ms = std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t_compile_start)
                         .count();
    out.ok = true;
    return out;
  }

  // External build mode: --ninja or --build-cmd (object targets only, never linking binary).
  std::vector<std::string> quoted_targets;
  quoted_targets.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    if (out.specs[i].orig_out_obj.empty()) {
      out.error_message = "could not determine object output path for '" + source_files[i] + "'";
      return out;
    }
    quoted_targets.push_back(shellQuote(out.specs[i].orig_out_obj));
  }
  const std::string targets_str = joinShellTokens(quoted_targets);
  const std::string& out_dir_str = out.abs_out_dir;

  std::string cmd;
  std::string run_cwd = out_dir_str;
  if (comp_opts.mode == BuildMode::Ninja) {
    const std::string tool = resolveNinjaTool();
    cmd = shellQuote(tool) + " -C " + shellQuote(out_dir_str);
    if (comp_opts.jobs > 0) cmd += " -j " + std::to_string(comp_opts.jobs);
    cmd += " " + targets_str;
    run_cwd.clear();  // -C already targets out_dir
  } else {
    cmd = comp_opts.build_cmd;
    cmd = replaceAll(cmd, "{out_dir}", shellQuote(out_dir_str));
    if (cmd.find("{targets}") != std::string::npos) {
      cmd = replaceAll(cmd, "{targets}", targets_str);
    } else {
      cmd += " " + targets_str;
    }
  }

  if (!quiet_stdout) {
    std::cout << "Building " << n << " object target(s) via " << out.mode_name << "...\n";
  }
  std::string build_out;
  int rc = runShellCommandInDir(run_cwd, cmd, build_out);
  out.compile_ms = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - t_compile_start)
                       .count();
  if (rc != 0) {
    out.error_message = out.mode_name + " build failed (exit " + std::to_string(rc) + "):\n" +
                        build_out;
    return out;
  }

  for (size_t i = 0; i < n; ++i) {
    fs::path built_obj = cache.abs_out / out.specs[i].orig_out_obj;
    std::error_code e2;
    if (dest_mode == CompileDestMode::InPlace) {
      if (!fs::exists(built_obj, e2)) {
        out.error_message = "expected built object not found: '" + built_obj.string() + "'";
        return out;
      }
    } else if (dest_mode == CompileDestMode::OutObjDir ||
               dest_mode == CompileDestMode::OverlayDir) {
      fs::copy_file(built_obj, stage_objs[i], fs::copy_options::overwrite_existing, e2);
      if (e2) {
        cleanupStaged();
        out.error_message = "failed to copy built object '" + built_obj.string() + "': " +
                            e2.message();
        return out;
      }
      fs::rename(stage_objs[i], out.output_objs[i], e2);
      if (e2) {
        cleanupStaged();
        out.error_message = "failed to publish object '" + out.output_objs[i] + "': " +
                            e2.message();
        return out;
      }
    } else {
      // Snapshot into temp dir so subsequent rebuilds cannot clobber live files during swap.
      fs::copy_file(built_obj, out.output_objs[i], fs::copy_options::overwrite_existing, e2);
      if (e2) {
        out.error_message = "failed to snapshot built object '" + built_obj.string() + "': " +
                            e2.message();
        return out;
      }
    }
    uint64_t sz = fs::file_size(out.output_objs[i], e2);
    json::Value fj = json::Value::object();
    fj["source"] = source_files[i];
    fj["target"] = out.specs[i].orig_out_obj;
    fj["output_path"] = out.output_objs[i];
    fj["bitcode_path"] = out.output_objs[i];
    fj["ok"] = true;
    fj["bitcode_bytes"] = sz;
    out.files_json.asArrayMut().push_back(std::move(fj));
  }

  out.compile_ms = std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - t_compile_start)
                       .count();
  out.ok = true;
  return out;
}

int cmdCompile(const std::vector<std::string>& args) {
  FastCompileOptions comp_opts;
  std::string out_dir_opt;
  std::string out_obj_dir;
  std::string overlay_dir;
  bool in_place = true;
  bool explicit_in_place = false;
  bool explicit_out_obj_dir = false;
  bool explicit_overlay_dir = false;
  bool using_overlay = false;
  bool user_set_split_lto = false;
  bool json_output = false;
  std::vector<std::string> source_files;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--out-dir" && i + 1 < args.size()) {
      out_dir_opt = args[++i];
    } else if (a.starts_with("--out-dir=")) {
      out_dir_opt = a.substr(10);
    } else if (a == "--in-place") {
      in_place = true;
      explicit_in_place = true;
    } else if (a == "--out-obj-dir" && i + 1 < args.size()) {
      out_obj_dir = args[++i];
      in_place = false;
      explicit_out_obj_dir = true;
    } else if (a.starts_with("--out-obj-dir=")) {
      out_obj_dir = a.substr(14);
      in_place = false;
      explicit_out_obj_dir = true;
    } else if (a == "--overlay-dir" && i + 1 < args.size()) {
      overlay_dir = args[++i];
      in_place = false;
      explicit_overlay_dir = true;
      using_overlay = true;
    } else if (a.starts_with("--overlay-dir=")) {
      overlay_dir = a.substr(14);
      in_place = false;
      explicit_overlay_dir = true;
      using_overlay = true;
    } else if (a == "--json") {
      json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else {
      int rc = parseCommonCompileFlag(args, i, comp_opts, &user_set_split_lto);
      if (rc < 0) return 1;
      if (rc > 0) continue;
      if (!a.starts_with("-")) source_files.push_back(a);
    }
  }

  auto emitJsonError = [&](const std::string& msg, double compile_ms = 0.0) {
    if (json_output) {
      json::Value obj = json::Value::object();
      obj["ok"] = false;
      obj["in_place"] = in_place;
      obj["compile_ms"] = std::round(compile_ms * 100.0) / 100.0;
      obj["error"] = msg;
      std::cout << json::dump(obj, 2) << "\n";
    } else {
      std::cerr << "Error: " << msg << "\n";
    }
  };

  if ((explicit_in_place && explicit_out_obj_dir) ||
      (explicit_in_place && explicit_overlay_dir) ||
      (explicit_out_obj_dir && explicit_overlay_dir)) {
    emitJsonError("--in-place, --out-obj-dir, and --overlay-dir are mutually exclusive.");
    return 1;
  }
  if (!explicit_in_place && !explicit_out_obj_dir && !explicit_overlay_dir) {
    if (const char* env_ov = std::getenv("LLVMVM_OBJ_OVERLAY_DIR"); env_ov && *env_ov) {
      overlay_dir = env_ov;
      in_place = false;
      using_overlay = true;
    }
  }
  if (source_files.empty()) {
    emitJsonError("compile requires at least one source file path.");
    return 1;
  }

  // When replacing an object in place or in an overlay directory, preserve -fsplit-lto-unit by
  // default so manifests referencing both foo.o#0 and foo.o#1 keep both sub-modules intact.
  if ((in_place || using_overlay) && !user_set_split_lto) {
    comp_opts.strip_split_lto = false;
  }

  const fs::path out_dir = out_dir_opt.empty() ? fs::path("out/LlvmVm") : fs::path(out_dir_opt);
  const CompileDestMode dest_mode =
      in_place ? CompileDestMode::InPlace
               : (using_overlay ? CompileDestMode::OverlayDir : CompileDestMode::OutObjDir);
  const std::string& dest_dir = using_overlay ? overlay_dir : out_obj_dir;

  auto res = compileBatch(out_dir, source_files, comp_opts, dest_mode, dest_dir, json_output);
  if (!res.ok) {
    if (json_output) emitJsonError(res.error_message, res.compile_ms);
    else if (comp_opts.mode != BuildMode::Local) std::cerr << res.error_message << "\n";
    else if (!res.error_message.starts_with("Compilation of '")) {
      std::cerr << "Error: " << res.error_message << "\n";
    }
    return 1;
  }

  if (json_output) {
    json::Value obj = json::Value::object();
    obj["ok"] = true;
    obj["mode"] = res.mode_name;
    obj["in_place"] = in_place;
    if (using_overlay) {
      std::error_code ec;
      obj["overlay_dir"] = fs::absolute(overlay_dir, ec).lexically_normal().string();
    }
    obj["out_dir"] = res.abs_out_dir;
    obj["compile_ms"] = std::round(res.compile_ms * 100.0) / 100.0;
    obj["files"] = std::move(res.files_json);
    std::cout << json::dump(obj, 2) << "\n";
  } else {
    std::cout << "Compiled " << source_files.size() << " file(s) in " << std::fixed
              << std::setprecision(1) << res.compile_ms << " ms ("
              << (in_place ? "updated in place"
                           : (using_overlay ? ("written to overlay " + overlay_dir)
                                            : ("written to " + out_obj_dir)))
              << ").\n";
  }
  return 0;
}

int cmdPrewarmPch(const std::vector<std::string>& args) {
  FastCompileOptions comp_opts;
  comp_opts.use_pch = true;
  std::string out_dir_opt;
  bool for_swap = false;
  bool user_set_split_lto = false;
  bool json_output = false;
  std::vector<std::string> source_files;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--out-dir" && i + 1 < args.size()) out_dir_opt = args[++i];
    else if (a.starts_with("--out-dir=")) out_dir_opt = a.substr(10);
    else if (a == "--for-swap") for_swap = true;
    else if (a == "--json") json_output = true;
    else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else {
      int rc = parseCommonCompileFlag(args, i, comp_opts, &user_set_split_lto);
      if (rc < 0) return 1;
      if (rc > 0) continue;
      if (!a.starts_with("-")) source_files.push_back(a);
    }
  }

  auto emitError = [&](const std::string& msg) -> int {
    if (json_output) {
      json::Value o = json::Value::object();
      o["ok"] = false;
      o["error"] = msg;
      std::cout << json::dump(o, 2) << "\n";
    } else {
      std::cerr << "Error: " << msg << "\n";
    }
    return 1;
  };

  if (source_files.empty()) {
    return emitError("prewarm-pch requires at least one source file path.");
  }
  // Match `compile-and-swap` (--no-split-lto) when --for-swap is given; otherwise match `compile`.
  if (!user_set_split_lto) comp_opts.strip_split_lto = for_swap;
  comp_opts.use_pch = true;
  comp_opts.pch_mode = PchMode::On;
  comp_opts.pch_mode_explicit = true;

  const fs::path out_dir = out_dir_opt.empty() ? fs::path("out/LlvmVm") : fs::path(out_dir_opt);
  NinjaRuleCache cache;
  if (Error init_err = cache.init(out_dir); !init_err.ok()) {
    return emitError(init_err.message);
  }

  const fs::path pch_dir = resolvePchCacheDir(comp_opts);
  std::error_code ec;
  fs::create_directories(pch_dir, ec);

  const auto t_start = std::chrono::steady_clock::now();
  const size_t n = source_files.size();
  std::vector<NinjaCompileSpec> specs(n);
  std::vector<PreparedPch> preps(n);
  std::vector<std::string> statuses(n, "skip");
  std::vector<double> key_ms;
  std::vector<std::string> key_errors;
  std::vector<size_t> key_rep_idx;
  std::unordered_map<std::string, size_t> key_to_slot;
  std::vector<size_t> file_to_slot(n, SIZE_MAX);

  for (size_t i = 0; i < n; ++i) {
    auto spec_res = findCompileCommand(cache, source_files[i], "/dev/null");
    if (!spec_res.ok()) {
      statuses[i] = "error";
      continue;
    }
    specs[i] = std::move(spec_res.value());
    preps[i] = prepareLocalPch(specs[i], source_files[i], pch_dir, comp_opts);
    if (!preps[i].eligible) {
      statuses[i] = "skip";
      continue;
    }
    auto [it, inserted] = key_to_slot.emplace(preps[i].key, key_rep_idx.size());
    if (inserted) key_rep_idx.push_back(i);
    file_to_slot[i] = it->second;
  }

  const size_t num_unique = key_rep_idx.size();
  std::vector<std::string> slot_status(num_unique, "hit");
  key_ms.assign(num_unique, 0.0);
  key_errors.resize(num_unique);
  std::vector<size_t> to_build;
  for (size_t s = 0; s < num_unique; ++s) {
    size_t idx = key_rep_idx[s];
    const auto& p = preps[idx];
    if (isPchFresh(p.pch_path, p.dep_path, specs[idx].work_dir, p.compiler_abs,
                   p.parsed.pcm_files)) {
      touchAtimeOnly(p.pch_path);
      slot_status[s] = "hit";
    } else {
      slot_status[s] = "warmed";
      to_build.push_back(s);
    }
  }

  if (!to_build.empty()) {
    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t nthreads =
        std::min<size_t>(to_build.size(), comp_opts.jobs > 0 ? comp_opts.jobs : hw);
    std::atomic<size_t> next{0};
    auto worker = [&]() {
      while (true) {
        size_t pos = next.fetch_add(1, std::memory_order_relaxed);
        if (pos >= to_build.size()) break;
        size_t s = to_build[pos];
        size_t idx = key_rep_idx[s];
        const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
        const std::string tag = std::to_string(getpid()) + "-prewarm-" + std::to_string(seq);
        const auto tp = std::chrono::steady_clock::now();
        bool ok = emitSharedPch(specs[idx], preps[idx], tag, key_errors[s]);
        key_ms[s] =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp)
                .count();
        if (!ok) slot_status[s] = "error";
      }
    };
    if (nthreads > 1) {
      std::vector<std::thread> threads;
      threads.reserve(nthreads);
      for (size_t t = 0; t < nthreads; ++t) threads.emplace_back(worker);
      for (auto& th : threads) th.join();
    } else {
      worker();
    }
  }

  std::unordered_set<std::string> protected_pchs;
  uint64_t warmed = 0, hits = 0, shared = 0, skipped = 0, errors = 0;
  std::unordered_set<size_t> seen_slot;
  json::Value::Array files_arr;
  files_arr.reserve(n);
  bool all_ok = true;

  for (size_t i = 0; i < n; ++i) {
    json::Value fj = json::Value::object();
    fj["source"] = source_files[i];
    size_t s = file_to_slot[i];
    if (s == SIZE_MAX) {
      fj["status"] = statuses[i];
      if (statuses[i] == "error") {
        all_ok = false;
        ++errors;
      } else {
        ++skipped;
      }
    } else {
      const bool first_for_slot = seen_slot.insert(s).second;
      std::string st = slot_status[s];
      if (st != "error") protected_pchs.insert(preps[i].pch_path.string());
      if (!first_for_slot && st != "error") {
        st = "shared";
        ++shared;
      } else if (st == "warmed") {
        ++warmed;
      } else if (st == "hit") {
        ++hits;
      } else {
        all_ok = false;
        ++errors;
        if (!key_errors[s].empty()) fj["error"] = key_errors[s];
      }
      fj["status"] = st;
      fj["pch_key"] = preps[i].key.substr(0, 16);
      fj["pch_path"] = preps[i].pch_path.string();
      if (first_for_slot && key_ms[s] > 0.0) {
        fj["pch_ms"] = std::round(key_ms[s] * 100.0) / 100.0;
      }
    }
    files_arr.emplace_back(std::move(fj));
  }

  if (!protected_pchs.empty()) evictPchCacheIfNeeded(pch_dir, protected_pchs);
  const double total_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_start).count();

  if (json_output) {
    json::Value o = json::Value::object();
    o["ok"] = all_ok;
    o["out_dir"] = cache.abs_out.string();
    o["pch_dir"] = pch_dir.string();
    o["unique_pchs"] = static_cast<uint64_t>(num_unique);
    o["warmed"] = warmed;
    o["hits"] = hits;
    o["shared"] = shared;
    o["skipped"] = skipped;
    o["errors"] = errors;
    o["total_ms"] = std::round(total_ms * 100.0) / 100.0;
    o["files"] = std::move(files_arr);
    std::cout << json::dump(o, 2) << "\n";
  } else {
    std::cout << "prewarm-pch " << (all_ok ? "OK" : "FAILED") << " in " << std::fixed
              << std::setprecision(1) << total_ms << " ms (" << num_unique
              << " unique: " << warmed << " warmed, " << hits << " hit, " << shared
              << " shared, " << skipped << " skipped, " << errors << " error).\n";
  }
  return all_ok ? 0 : 1;
}

int executeCompileAndSwap(const TargetFilter& filter,
                          const std::string& out_dir_opt,
                          const std::vector<std::string>& source_files,
                          const std::vector<std::string>& module_id_overrides,
                          uint32_t sub_mod,
                          bool pin_sub_mod,
                          const SwapRpcOptions& rpc_opts,
                          const FastCompileOptions& comp_opts) {
  auto emitJsonError = [&](const std::string& msg, double compile_ms = 0.0) {
    if (filter.json_output) {
      json::Value obj = json::Value::object();
      obj["ok"] = false;
      obj["compile_ms"] = std::round(compile_ms * 100.0) / 100.0;
      obj["error"] = msg;
      std::cout << json::dump(obj, 2) << "\n";
    } else {
      std::cerr << "Error: " << msg << "\n";
    }
  };

  if (source_files.empty()) {
    emitJsonError("compile-and-swap requires at least one source file path.");
    return 1;
  }
  if (!module_id_overrides.empty() && module_id_overrides.size() != source_files.size()) {
    emitJsonError("--module was passed " + std::to_string(module_id_overrides.size()) +
                  " time(s) for " + std::to_string(source_files.size()) +
                  " source file(s); specify --module once per file or omit it.");
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    emitJsonError("no matching live llvmvm processes found.");
    return 1;
  }

  fs::path out_dir = out_dir_opt;
  if (out_dir.empty()) {
    for (const auto& t : targets) {
      if (!t.manifest_path.empty()) {
        fs::path cand = fs::path(t.manifest_path).parent_path();
        std::error_code ec;
        if (fs::exists(cand / "build.ninja", ec) ||
            fs::exists(cand / "compile_commands.json", ec)) {
          out_dir = cand;
          break;
        }
      }
    }
    if (out_dir.empty()) out_dir = "out/LlvmVm";
  }

  auto batch = compileBatch(out_dir, source_files, comp_opts, CompileDestMode::TempSnapshot, {},
                            filter.json_output);
  if (!batch.ok) {
    if (filter.json_output) emitJsonError(batch.error_message, batch.compile_ms);
    else if (comp_opts.mode != BuildMode::Local) std::cerr << batch.error_message << "\n";
    else if (!batch.error_message.starts_with("Compilation of '")) {
      std::cerr << "Error: " << batch.error_message << "\n";
    }
    return 1;
  }

  const size_t n = source_files.size();
  if (!filter.json_output) {
    std::cout << "Compiled " << n << " file(s) in " << std::fixed << std::setprecision(1)
              << batch.compile_ms << " ms. Broadcasting atomic swap to " << targets.size()
              << " process(es)...\n";
  }

  std::vector<SwapModuleInput> inputs;
  inputs.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    SwapModuleInput in;
    in.bitcode_path = batch.output_objs[i];
    in.sub_module_index = sub_mod;
    in.pin_sub_module = pin_sub_mod;
    if (!module_id_overrides.empty()) {
      in.module_id = module_id_overrides[i];
    } else if (!batch.specs[i].orig_out_obj.empty()) {
      in.module_id = batch.specs[i].orig_out_obj + "#" + std::to_string(sub_mod);
    }
    inputs.push_back(std::move(in));
  }

  json::Value results_arr;
  bool swap_ok = dispatchSwapAgainstTargets(targets, inputs, rpc_opts,
                                            /*emit_text=*/!filter.json_output, results_arr);
  if (filter.json_output) {
    json::Value out = json::Value::object();
    out["ok"] = swap_ok;
    out["mode"] = batch.mode_name;
    out["compile_ms"] = std::round(batch.compile_ms * 100.0) / 100.0;
    out["files"] = std::move(batch.files_json);
    out["results"] = std::move(results_arr);
    std::cout << json::dump(out, 2) << "\n";
  }
  return swap_ok ? 0 : 1;
}

int cmdCompileAndSwap(const std::vector<std::string>& args) {
  TargetFilter filter;
  SwapRpcOptions rpc_opts;
  FastCompileOptions comp_opts;
  std::string out_dir;
  std::vector<std::string> module_ids;
  uint32_t sub_mod = 0;
  bool pin_sub_mod = false;
  std::vector<std::string> source_files;

  for (size_t i = 0; i < args.size(); ++i) {
    int tmp_int = 0;
    const std::string& a = args[i];
    if (a == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (a == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (a == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (a == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (a == "--out-dir" && i + 1 < args.size()) out_dir = args[++i];
    else if (a.starts_with("--out-dir=")) out_dir = a.substr(10);
    else if (a == "--module" && i + 1 < args.size()) module_ids.push_back(args[++i]);
    else if (a == "--sub-module" && i + 1 < args.size()) {
      sub_mod = static_cast<uint32_t>(std::stoul(args[++i]));
      pin_sub_mod = true;
    } else if (a == "--tier" && i + 1 < args.size()) {
      rpc_opts.tier_opt = std::stoi(args[++i]);
    } else if (parseKeyValIntFlag(args, i, "--codegen-opt", tmp_int)) {
      rpc_opts.codegen_opt_level = tmp_int;
    } else if (a == "--no-parallel") {
      rpc_opts.parallel_compile = false;
    } else if (parseKeyValIntFlag(args, i, "--timeout", rpc_opts.timeout_ms)) {
    } else if (a == "--allow-state-reset") {
      rpc_opts.allow_state_reset = true;
    } else if (a == "--force-breaking") {
      rpc_opts.force_breaking = true;
    } else if (a == "--json") {
      filter.json_output = true;
    } else if (a == "-h" || a == "--help") {
      printUsage();
      return 0;
    } else {
      int rc = parseCommonCompileFlag(args, i, comp_opts);
      if (rc < 0) return 1;
      if (rc > 0) continue;
      if (!a.starts_with("-")) source_files.push_back(a);
    }
  }

  return executeCompileAndSwap(filter, out_dir, source_files, module_ids, sub_mod, pin_sub_mod,
                               rpc_opts, comp_opts);
}

int cmdRollback(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string module_id;
  GenerationId target_gen = 0;
  bool have_gen = false;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {}
    else if (args[i] == "--json") filter.json_output = true;
    else if (!args[i].starts_with("-")) {
      if (module_id.empty()) module_id = args[i];
      else if (!have_gen) {
        target_gen = static_cast<GenerationId>(std::stoul(args[i]));
        have_gen = true;
      }
    }
  }

  if (module_id.empty()) {
    std::cerr << "Error: rollback requires <module_id> [generation].\n";
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm processes found.\n";
    return 1;
  }

  json::Value params = json::Value::object();
  params["module_id"] = module_id;
  params["generation"] = target_gen;
  const std::string req = buildRpcRequest(1, "rollback", params);

  std::vector<std::optional<Result<std::string>>> responses(targets.size());
  if (targets.size() > 1) {
    std::vector<std::thread> threads;
    threads.reserve(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
      threads.emplace_back([&, i]() {
        responses[i].emplace(
            ControlClient::sendRequest(targets[i].socket_path, req, filter.timeout_ms));
      });
    }
    for (auto& th : threads) th.join();
  } else {
    responses[0].emplace(
        ControlClient::sendRequest(targets[0].socket_path, req, filter.timeout_ms));
  }

  bool all_ok = true;
  json::Value results = json::Value::array();
  for (size_t i = 0; i < targets.size(); ++i) {
    const auto& t = targets[i];
    const auto& resp = *responses[i];
    if (!resp.ok()) {
      all_ok = false;
      std::cerr << "[pid " << t.pid << "] RPC failed: " << resp.error().message << "\n";
      continue;
    }
    auto parsed = json::parse(resp.value());
    const auto* res = (parsed.ok() && parsed.value().isObject())
                          ? parsed.value().get("result")
                          : nullptr;
    const bool ok = res && res->get("ok") && res->get("ok")->asBool();
    if (!ok) all_ok = false;

    if (filter.json_output) {
      json::Value r = res ? *res : json::Value::object();
      r["pid"] = t.pid;
      results.asArrayMut().push_back(std::move(r));
    } else if (ok) {
      uint64_t ep = res->get("new_epoch") ? res->get("new_epoch")->asUint() : 0;
      std::cout << "[pid " << t.pid << " (" << processRoleToString(t.role)
                << ")] rollback OK: epoch=" << ep << formatTimingsSuffix(res) << "\n";
    } else {
      std::string msg = (res && res->get("error_message"))
                            ? res->get("error_message")->asString()
                            : "rollback failed";
      std::cerr << "[pid " << t.pid << "] rollback FAILED: " << msg << "\n";
    }
  }
  if (filter.json_output) std::cout << json::dump(results, 2) << "\n";
  return all_ok ? 0 : 1;
}

int cmdTier(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string symbol_regex;
  std::optional<int> tier_val;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (parseKeyValIntFlag(args, i, "--timeout", filter.timeout_ms)) {}
    else if (args[i] == "--json") filter.json_output = true;
    else if (!args[i].starts_with("-")) {
      if (symbol_regex.empty()) symbol_regex = args[i];
      else if (!tier_val.has_value()) tier_val = std::stoi(args[i]);
    }
  }

  if (symbol_regex.empty() || !tier_val.has_value() || (*tier_val != 0 && *tier_val != 1)) {
    std::cerr << "Error: tier requires <symbol_regex> <0|1>.\n";
    return 1;
  }

  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm processes found.\n";
    return 1;
  }

  json::Value params = json::Value::object();
  params["symbol_regex"] = symbol_regex;
  params["tier"] = *tier_val;
  const std::string req = buildRpcRequest(1, "tier", params);

  std::vector<std::optional<Result<std::string>>> responses(targets.size());
  if (targets.size() > 1) {
    std::vector<std::thread> threads;
    threads.reserve(targets.size());
    for (size_t i = 0; i < targets.size(); ++i) {
      threads.emplace_back([&, i]() {
        responses[i].emplace(
            ControlClient::sendRequest(targets[i].socket_path, req, filter.timeout_ms));
      });
    }
    for (auto& th : threads) th.join();
  } else {
    responses[0].emplace(
        ControlClient::sendRequest(targets[0].socket_path, req, filter.timeout_ms));
  }

  bool all_ok = true;
  json::Value results = json::Value::array();
  for (size_t i = 0; i < targets.size(); ++i) {
    const auto& t = targets[i];
    const auto& resp = *responses[i];
    if (!resp.ok()) {
      all_ok = false;
      std::cerr << "[pid " << t.pid << "] RPC failed: " << resp.error().message << "\n";
      continue;
    }
    auto parsed = json::parse(resp.value());
    const auto* res = (parsed.ok() && parsed.value().isObject())
                          ? parsed.value().get("result")
                          : nullptr;
    const bool ok = res && res->get("ok") && res->get("ok")->asBool();
    if (!ok) all_ok = false;
    if (filter.json_output) {
      json::Value r = res ? *res : json::Value::object();
      r["pid"] = t.pid;
      results.asArrayMut().push_back(std::move(r));
    } else if (ok) {
      uint64_t cnt = res->get("switched_count") ? res->get("switched_count")->asUint() : 0;
      std::cout << "[pid " << t.pid << " (" << processRoleToString(t.role)
                << ")] switched " << cnt << " function(s) to Tier " << *tier_val << "\n";
    } else {
      std::cerr << "[pid " << t.pid << "] tier switch failed: " << resp.value() << "\n";
    }
  }
  if (filter.json_output) std::cout << json::dump(results, 2) << "\n";
  return all_ok ? 0 : 1;
}

bool isBitcodeOrIrExt(const std::string& ext) {
  return ext == ".bc" || ext == ".ll" || ext == ".o";
}

bool isSourceExt(const std::string& ext) {
  return ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".c";
}

int cmdWatch(const std::vector<std::string>& args) {
  TargetFilter filter;
  SwapRpcOptions rpc_opts;
  FastCompileOptions comp_opts;
  std::string out_dir;
  int debounce_ms = 150;
  std::vector<std::string> paths;

  for (size_t i = 0; i < args.size(); ++i) {
    const std::string& a = args[i];
    if (a == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (a == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (a == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (a == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (a == "--out-dir" && i + 1 < args.size()) out_dir = args[++i];
    else if (a == "--local") comp_opts.mode = BuildMode::Local;
    else if (a == "--ninja") comp_opts.mode = BuildMode::Ninja;
    else if (a == "--build-cmd" && i + 1 < args.size()) {
      comp_opts.mode = BuildMode::CustomCmd;
      comp_opts.build_cmd = args[++i];
    } else if (a.starts_with("--build-cmd=")) {
      comp_opts.mode = BuildMode::CustomCmd;
      comp_opts.build_cmd = a.substr(12);
    } else if (a == "--no-pch") {
      comp_opts.use_pch = false;
      comp_opts.pch_mode = PchMode::Off;
      comp_opts.pch_mode_explicit = true;
    } else if (a == "--pch") {
      comp_opts.use_pch = true;
      comp_opts.pch_mode = PchMode::On;
      comp_opts.pch_mode_explicit = true;
    } else if (a == "--pch-mode" && i + 1 < args.size()) {
      PchMode m = PchMode::Auto;
      if (!parsePchModeValue(args[++i], m)) {
        std::cerr << "Error: --pch-mode must be auto, on, off, or lazy.\n";
        return 1;
      }
      comp_opts.pch_mode = m;
      comp_opts.use_pch = (m != PchMode::Off);
      comp_opts.pch_mode_explicit = true;
    } else if (a.starts_with("--pch-mode=")) {
      PchMode m = PchMode::Auto;
      if (!parsePchModeValue(a.substr(11), m)) {
        std::cerr << "Error: --pch-mode must be auto, on, off, or lazy.\n";
        return 1;
      }
      comp_opts.pch_mode = m;
      comp_opts.use_pch = (m != PchMode::Off);
      comp_opts.pch_mode_explicit = true;
    } else if (a == "--allow-state-reset") {
      rpc_opts.allow_state_reset = true;
    } else if (parseKeyValIntFlag(args, i, "--timeout", rpc_opts.timeout_ms)) {
    } else if (parseKeyValIntFlag(args, i, "--debounce-ms", debounce_ms)) {
    } else if (!a.starts_with("-")) {
      paths.push_back(a);
    }
  }

  if (paths.empty()) {
    std::cerr << "Error: watch requires at least one file or directory path.\n";
    return 1;
  }

  int ifd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
  if (ifd < 0) {
    std::cerr << "Error: inotify_init1 failed: " << std::strerror(errno) << "\n";
    return 1;
  }

  std::unordered_map<int, fs::path> wd_to_dir;
  std::unordered_map<std::string, std::set<std::string>> dir_file_filters;
  std::unordered_map<std::string, int> dir_to_wd;

  constexpr uint32_t kMask = IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE;
  std::error_code ec;
  for (const auto& p_str : paths) {
    fs::path p = fs::absolute(p_str, ec);
    if (!fs::exists(p, ec)) {
      std::cerr << "Error: watch target does not exist: " << p_str << "\n";
      close(ifd);
      return 1;
    }
    fs::path watch_dir = fs::is_directory(p, ec) ? p : p.parent_path();
    std::string dir_key = watch_dir.string();
    if (!dir_to_wd.count(dir_key)) {
      int wd = inotify_add_watch(ifd, dir_key.c_str(), kMask);
      if (wd < 0) {
        std::cerr << "Error: inotify_add_watch(" << dir_key << ") failed: "
                  << std::strerror(errno) << "\n";
        close(ifd);
        return 1;
      }
      dir_to_wd[dir_key] = wd;
      wd_to_dir[wd] = watch_dir;
    }
    if (!fs::is_directory(p, ec)) {
      dir_file_filters[dir_key].insert(p.filename().string());
    } else {
      dir_file_filters[dir_key].clear();
    }
  }

  std::signal(SIGINT, watchSignalHandler);
  std::signal(SIGTERM, watchSignalHandler);
  std::cout << "Watching " << paths.size() << " path(s) for live hotswap (Ctrl+C to stop)...\n";

  std::unordered_map<std::string, std::chrono::steady_clock::time_point> pending;
  alignas(inotify_event) char buf[8192];

  while (!g_stop_watch.load(std::memory_order_acquire)) {
    struct pollfd pfd {ifd, POLLIN, 0};
    int pr = poll(&pfd, 1, 50);
    if (pr > 0 && (pfd.revents & POLLIN)) {
      ssize_t len = read(ifd, buf, sizeof(buf));
      if (len > 0) {
        ssize_t offset = 0;
        while (offset < len) {
          const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + offset);
          if (ev->len > 0) {
            auto dit = wd_to_dir.find(ev->wd);
            if (dit != wd_to_dir.end()) {
              std::string fname(ev->name);
              const std::string dir_key = dit->second.string();
              const auto& allowed = dir_file_filters[dir_key];
              if (allowed.empty() || allowed.count(fname)) {
                fs::path full = dit->second / fname;
                std::string ext = full.extension().string();
                if (isBitcodeOrIrExt(ext) || isSourceExt(ext)) {
                  pending[full.string()] = std::chrono::steady_clock::now();
                }
              }
            }
          }
          offset += static_cast<ssize_t>(sizeof(struct inotify_event) + ev->len);
        }
      }
    }

    auto now = std::chrono::steady_clock::now();
    std::vector<std::string> ready_bc;
    std::vector<std::string> ready_src;
    for (auto it = pending.begin(); it != pending.end();) {
      if (std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second).count() >=
          debounce_ms) {
        std::string ext = fs::path(it->first).extension().string();
        if (isBitcodeOrIrExt(ext)) ready_bc.push_back(it->first);
        else if (isSourceExt(ext)) ready_src.push_back(it->first);
        it = pending.erase(it);
      } else {
        ++it;
      }
    }
    if (!ready_bc.empty()) {
      std::sort(ready_bc.begin(), ready_bc.end());
      std::cout << "\n[watch] bitcode change detected (" << ready_bc.size() << " file(s))\n";
      auto targets = resolveTargets(filter);
      std::vector<SwapModuleInput> inputs;
      inputs.reserve(ready_bc.size());
      for (const auto& f : ready_bc) {
        SwapModuleInput in;
        in.bitcode_path = f;
        inputs.push_back(std::move(in));
      }
      executeSwapAgainstTargets(targets, inputs, rpc_opts, false);
    }
    if (!ready_src.empty()) {
      std::sort(ready_src.begin(), ready_src.end());
      std::cout << "\n[watch] source change detected (" << ready_src.size() << " file(s))\n";
      executeCompileAndSwap(filter, out_dir, ready_src, {}, 0, false, rpc_opts, comp_opts);
    }
  }

  close(ifd);
  std::cout << "\nWatch stopped.\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printUsage();
    return 1;
  }

  std::string cmd = argv[1];
  std::vector<std::string> args;
  for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);

  if (cmd == "-h" || cmd == "--help" || cmd == "help") {
    printUsage();
    return 0;
  }
  if (cmd == "ps") return cmdPs(args);
  if (cmd == "inspect") return cmdInspect(args);
  if (cmd == "symbolize") return cmdSymbolize(args);
  if (cmd == "warmset-preload") return cmdWarmsetPreload(args);
  if (cmd == "save-warmset") return cmdSaveWarmset(args);
  if (cmd == "merge-warmsets") return cmdMergeWarmsets(args);
  if (cmd == "swap") return cmdSwap(args);
  if (cmd == "build-objs") return cmdBuildObjs(args);
  if (cmd == "compile") return cmdCompile(args);
  if (cmd == "prewarm-pch") return cmdPrewarmPch(args);
  if (cmd == "compile-and-swap") return cmdCompileAndSwap(args);
  if (cmd == "rollback") return cmdRollback(args);
  if (cmd == "tier") return cmdTier(args);
  if (cmd == "watch") return cmdWatch(args);

  std::cerr << "Unknown command: " << cmd << "\n\n";
  printUsage();
  return 1;
}
