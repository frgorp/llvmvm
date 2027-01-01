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
#include <string_view>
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
      << "  swap [--pid <pid> | --role <browser|renderer|gpu|utility|zygote|standalone|all>]\n"
      << "       [--session <id>] [--module <id> ...] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--codegen-opt=<0|1|2>] [--no-parallel] [--timeout <ms>]\n"
      << "       [--allow-state-reset] [--force-breaking] [--json] <file.o|file.bc|file.ll> [...]\n"
      << "      Atomically swap one or more bitcode modules into matching live processes.\n"
      << "      Repeat --module once per input file to pin explicit module IDs.\n\n"
      << "  build-objs [--out-dir <out/LlvmVm>] --target <name>\n"
      << "       [--reindex [--full-reindex]] [--manifest <path>] [--build-cmd <cmd>]\n"
      << "       [--jobs <N> | -j <N>] [--no-order-only] [--no-regen] [--skip-host-generators]\n"
      << "       [--dry-run | -n] [--keep-ninja-file] [--json]\n"
      << "      Rebuild ONLY the dirty link-step inputs (.o, .a, .rlib, .so, and order-only data deps)\n"
      << "      of a Ninja target, skipping the final LINK step (useful after header edits). Before\n"
      << "      parsing link edges, checks `build.ninja`'s generator rule/depfile (unless --no-regen)\n"
      << "      and regenerates `build.ninja` automatically when build files change (e.g. BUILD.gn or\n"
      << "      CMakeLists.txt). With --skip-host-generators, omits executable link edges for any\n"
      << "      other executable that already exists on disk (e.g. snapshot/code-cache generators) via\n"
      << "      a temporary shadow Ninja graph; safe when editing headers/schemas that do not change\n"
      << "      the generator binary's behavior (run a full build-objs after VM snapshot, IDL, or\n"
      << "      generator-code layout changes). Uses $LLVMVM_BUILD_CMD (when --build-cmd is omitted),\n"
      << "      else $NINJA, else `autoninja` if on PATH, else `ninja`, via a temporary\n"
      << "      `subninja` wrapper with chunked phony targets (avoids OS argv length limits on large\n"
      << "      targets). With --build-cmd (or --build-cmd=CMD), {out_dir}, {ninja_file}, and\n"
      << "      {targets} are substituted (otherwise `-f <wrapper> <phony>` is appended with\n"
      << "      cwd=<out-dir>). With --reindex, runs `llvmvm-index --incremental --ninja-dir <out-dir>\n"
      << "      --target <name> -o <manifest>` afterwards (pass --full-reindex to omit --incremental).\n\n"
      << "  compile [--out-dir <out/LlvmVm>] [--in-place | --out-obj-dir <dir>]\n"
      << "       [--local | --ninja | --build-cmd <cmd>] [--jobs <N> | -j <N>]\n"
      << "       [--opt=<0|1|2|3>] [--no-debug | --keep-debug] [--keep-plugins]\n"
      << "       [--keep-split-lto | --no-split-lto] [--keep-sanitizers] [--keep-warnings]\n"
      << "       [--pch | --no-pch] [--pch-dir <dir>] [--extra-flag <flag>] [--json] <file.cc> [...]\n"
      << "      Recompile one or more TUs concurrently without connecting to a live process (for\n"
      << "      one-shot test binaries or staged swaps). Reuses the Ninja rule cache and auto-preamble\n"
      << "      PCH cache. Defaults to --in-place (atomic temp+rename over each Ninja target .o inside\n"
      << "      <out-dir>) and preserves -fsplit-lto-unit so multi-submodule (#0/#1) manifests remain\n"
      << "      valid on restart; pass --no-split-lto to strip it, or --out-obj-dir <dir> to emit\n"
      << "      objects under a separate directory (preserving relative object paths).\n\n"
      << "  compile-and-swap [--pid <pid> | --role <role|all>] [--session <id>]\n"
      << "       [--out-dir <out/LlvmVm>] [--module <id> ...] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--local | --ninja | --build-cmd <cmd>] [--jobs <N> | -j <N>]\n"
      << "       [--opt=<0|1|2>] [--no-debug | --keep-debug] [--keep-plugins]\n"
      << "       [--no-split-lto | --keep-split-lto] [--keep-sanitizers] [--keep-warnings]\n"
      << "       [--pch | --no-pch] [--pch-dir <dir>] [--extra-flag <flag>]\n"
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
  std::string pch_dir;  // empty = default ~/.cache/llvmvm/pch
  std::vector<std::string> extra_flags;
};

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
    if (sub == "toolchain.ninja") {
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
    } else if (fs::is_directory(st) && fname[0] != '.' && fname != "obj" && fname != "gen") {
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

struct ShadowNinjaResult {
  bool rewrote_root = false;
  std::vector<std::string> skipped_names;
  double elapsed_ms = 0.0;
};

// Rewrites `build.ninja` (and only affected level-1 toolchain files plus basename-matched
// leaf subninjas) into `abs_out / tmp_rel_name`, commenting out executable link edges whose
// outputs already exist on disk and are not the requested target.
Result<ShadowNinjaResult> shadowNinjaWithoutHostGenerators(const fs::path& abs_out,
                                                           const std::string& tmp_rel_name,
                                                           const std::string& target_output) {
  const auto t0 = std::chrono::steady_clock::now();
  ShadowNinjaResult result;
  const fs::path tmp_dir = abs_out / tmp_rel_name;
  const std::string canonical_target = normalizeNinjaRelPath(target_output);
  const auto exec_basenames = collectExistingExecBasenames(abs_out);
  if (exec_basenames.empty()) {
    result.elapsed_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return result;
  }

  std::unordered_map<std::string, bool> visited_rewritten;
  std::unordered_set<std::string> visiting;
  std::unordered_set<std::string> skipped_set;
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
              if (!canonical_target.empty() && lo == canonical_target) {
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
        if (::mkdir(tmp_dir.c_str(), 0700) != 0 && errno != EEXIST) {
          shadow_err = "failed to create temporary shadow directory '" + tmp_dir.string() +
                       "': " + std::strerror(errno);
          visiting.erase(norm_rel);
          return false;
        }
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
  result.elapsed_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
  return result;
}

int cmdBuildObjs(const std::vector<std::string>& args) {
  std::string out_dir_opt = "out/LlvmVm";
  std::string target;
  std::string manifest_path;
  std::string build_cmd;
  bool reindex = false;
  bool full_reindex = false;
  bool include_order_only = true;
  bool auto_regen = true;
  bool skip_host_generators = false;
  bool dry_run = false;
  bool keep_ninja_file = false;
  bool json_output = false;
  size_t jobs = 0;

  for (size_t i = 0; i < args.size(); ++i) {
    int tmp_int = 0;
    const std::string& a = args[i];
    if (a == "--out-dir" && i + 1 < args.size()) out_dir_opt = args[++i];
    else if (a.starts_with("--out-dir=")) out_dir_opt = a.substr(10);
    else if (a == "--target" && i + 1 < args.size()) target = args[++i];
    else if (a.starts_with("--target=")) target = a.substr(9);
    else if (a == "--manifest" && i + 1 < args.size()) manifest_path = args[++i];
    else if (a.starts_with("--manifest=")) manifest_path = a.substr(11);
    else if (a == "--build-cmd" && i + 1 < args.size()) build_cmd = args[++i];
    else if (a.starts_with("--build-cmd=")) build_cmd = a.substr(12);
    else if (a == "--reindex") reindex = true;
    else if (a == "--full-reindex") { reindex = true; full_reindex = true; }
    else if (a == "--no-order-only") include_order_only = false;
    else if (a == "--no-regen") auto_regen = false;
    else if (a == "--skip-host-generators") skip_host_generators = true;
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
    } else if (!a.starts_with("-") && target.empty()) {
      target = a;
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

  if (target.empty()) {
    return emitError("build-objs requires --target <name>.");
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
            o["target"] = target;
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

  auto edge_res = findNinjaLinkEdge(abs_out, target);
  if (!edge_res.ok()) {
    return emitError(edge_res.error().message);
  }
  const NinjaLinkEdge& edge = edge_res.value();

  // Deduplicate inputs while preserving raw Ninja escapes and deterministic order.
  std::vector<std::string> primary_inputs;
  primary_inputs.reserve(edge.explicit_inputs.size() + edge.implicit_inputs.size() +
                         edge.solibs.size());
  std::unordered_set<std::string> seen;
  auto pushUnique = [&](const std::vector<std::string>& src, std::vector<std::string>& dst) {
    for (const auto& tok : src) {
      if (!tok.empty() && seen.insert(tok).second) dst.push_back(tok);
    }
  };
  pushUnique(edge.explicit_inputs, primary_inputs);
  pushUnique(edge.implicit_inputs, primary_inputs);
  pushUnique(edge.solibs, primary_inputs);

  std::vector<std::string> oo_inputs;
  if (include_order_only) {
    oo_inputs.reserve(edge.order_only_inputs.size());
    pushUnique(edge.order_only_inputs, oo_inputs);
  }

  const std::string safe_name = sanitizeNinjaIdent(stripDotSlash(target));
  const std::string pid_str = std::to_string(getpid());
  const std::string wrapper_name = "llvmvm_nolink_" + safe_name + "_" + pid_str + ".ninja";
  const fs::path wrapper_path = abs_out / wrapper_name;
  const std::string shadow_dir_name = ".llvmvm_tmp_" + pid_str;
  const fs::path shadow_dir = abs_out / shadow_dir_name;
  const std::string phony_root = "__llvmvm_nolink_" + safe_name;

  struct TempArtifactRemover {
    fs::path wrapper;
    fs::path shadow_dir;
    bool enabled = true;
    ~TempArtifactRemover() {
      if (enabled) {
        std::error_code e2;
        fs::remove(wrapper, e2);
        fs::remove_all(shadow_dir, e2);
      }
    }
  } remover{wrapper_path, shadow_dir, !keep_ninja_file};

  std::string root_subninja = "build.ninja";
  std::vector<std::string> skipped_host_gen_names;
  double shadow_ms = 0.0;
  if (skip_host_generators) {
    auto sh_res = shadowNinjaWithoutHostGenerators(abs_out, shadow_dir_name, edge.output);
    if (!sh_res.ok()) {
      return emitError(sh_res.error().message);
    }
    shadow_ms = sh_res.value().elapsed_ms;
    skipped_host_gen_names = std::move(sh_res.value().skipped_names);
    if (sh_res.value().rewrote_root) {
      root_subninja = shadow_dir_name + "/build.ninja";
    }
  }

  // Use `subninja build.ninja` (not `include build.ninja`) so both standard ninja and
  // alternate Ninja-compatible build drivers load the graph cleanly without mutating scope,
  // and chunk phony edges into <=256 inputs each to avoid single-line or ARG_MAX limits.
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

  if (!writeStringToFile(wrapper_path, ninja_src)) {
    return emitError("failed to write temporary ninja wrapper '" + wrapper_path.string() + "'");
  }

  if (build_cmd.empty()) {
    if (const char* env_cmd = std::getenv("LLVMVM_BUILD_CMD"); env_cmd && *env_cmd) {
      build_cmd = env_cmd;
    }
  }

  std::string cmd;
  std::string run_cwd;
  const std::string out_dir_str = abs_out.string();
  if (build_cmd.empty()) {
    const std::string tool = resolveNinjaTool();
    cmd = shellQuote(tool) + " -C " + shellQuote(out_dir_str) +
          " -f " + shellQuote(wrapper_name);
    if (jobs > 0) cmd += " -j " + std::to_string(jobs);
    if (dry_run) cmd += " -n";
    cmd += " " + shellQuote(phony_root);
  } else {
    cmd = build_cmd;
    const bool has_nf = (cmd.find("{ninja_file}") != std::string::npos ||
                         cmd.find("{ninja_path}") != std::string::npos);
    const bool has_t = (cmd.find("{targets}") != std::string::npos);
    cmd = replaceAll(cmd, "{out_dir}", shellQuote(out_dir_str));
    cmd = replaceAll(cmd, "{ninja_file}", shellQuote(wrapper_name));
    cmd = replaceAll(cmd, "{ninja_path}", shellQuote(wrapper_path.string()));
    cmd = replaceAll(cmd, "{targets}", shellQuote(phony_root));
    if (!has_nf && !has_t) {
      cmd += " -f " + shellQuote(wrapper_name);
      if (jobs > 0) cmd += " -j " + std::to_string(jobs);
      if (dry_run) cmd += " -n";
      cmd += " " + shellQuote(phony_root);
    }
    run_cwd = out_dir_str;
  }

  if (!json_output) {
    std::cout << "Building link inputs for '" << edge.output << "' ("
              << edge.explicit_inputs.size() << " explicit, "
              << edge.implicit_inputs.size() << " implicit, "
              << edge.solibs.size() << " solibs, "
              << oo_inputs.size() << " order-only; skipping '" << edge.rule << "'";
    if (skip_host_generators) {
      std::cout << ", " << skipped_host_gen_names.size() << " host generator(s)";
    }
    std::cout << ")" << (dry_run ? " [dry-run]" : "") << "...\n";
  }

  const auto t_build = std::chrono::steady_clock::now();
  std::string build_out;
  int rc = json_output ? runShellCommandInDir(run_cwd, cmd, build_out)
                       : runShellCommandStreaming(run_cwd, cmd);
  const double build_ms =
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_build).count();
  if (rc != 0) {
    std::string msg = "build-objs failed (exit " + std::to_string(rc) + ")";
    if (!build_out.empty()) msg += ":\n" + build_out;
    return emitError(msg);
  }

  bool did_reindex = false;
  double reindex_ms = 0.0;
  std::string final_manifest;
  if (reindex && !dry_run) {
    auto indexer = findLlvmvmIndexBinary();
    if (!indexer) {
      return emitError("could not locate 'llvmvm-index' next to llvmvm-ctl or on PATH");
    }
    if (manifest_path.empty()) {
      std::string base = fs::path(stripDotSlash(edge.output)).filename().string();
      final_manifest = (abs_out / (base + "-vm.llvmvm.manifest")).string();
    } else {
      final_manifest = manifest_path;
    }
    std::string idx_cmd = shellQuote(*indexer);
    if (!full_reindex) idx_cmd += " --incremental";
    idx_cmd += " --ninja-dir " + shellQuote(out_dir_str) +
               " --target " + shellQuote(target) + " -o " + shellQuote(final_manifest);
    if (!json_output) {
      std::cout << "Re-indexing manifest -> " << final_manifest << "...\n";
    }
    const auto t_idx = std::chrono::steady_clock::now();
    std::string idx_out;
    int irc = json_output ? runShellCommandInDir("", idx_cmd, idx_out)
                          : runShellCommandStreaming("", idx_cmd);
    reindex_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_idx).count();
    if (irc != 0) {
      std::string msg = "llvmvm-index failed (exit " + std::to_string(irc) + ")";
      if (!idx_out.empty()) msg += ":\n" + idx_out;
      return emitError(msg);
    }
    did_reindex = true;
  }

  if (json_output) {
    json::Value o = json::Value::object();
    o["ok"] = true;
    o["out_dir"] = out_dir_str;
    o["target"] = target;
    o["link_output"] = edge.output;
    o["link_rule"] = edge.rule;
    o["source_ninja"] = edge.source_ninja;
    o["explicit_inputs"] = static_cast<uint64_t>(edge.explicit_inputs.size());
    o["implicit_inputs"] = static_cast<uint64_t>(edge.implicit_inputs.size());
    o["solibs"] = static_cast<uint64_t>(edge.solibs.size());
    o["order_only_inputs"] = static_cast<uint64_t>(oo_inputs.size());
    o["skipped_host_generators"] = static_cast<uint64_t>(skipped_host_gen_names.size());
    json::Value::Array skipped_arr;
    skipped_arr.reserve(skipped_host_gen_names.size());
    for (const auto& name : skipped_host_gen_names) skipped_arr.emplace_back(name);
    o["skipped_host_generator_names"] = std::move(skipped_arr);
    o["shadow_ms"] = std::round(shadow_ms * 100.0) / 100.0;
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
    std::cout << json::dump(o, 2) << "\n";
  } else {
    std::cout << "build-objs OK in " << std::fixed << std::setprecision(1) << build_ms << " ms";
    if (skip_host_generators) {
      std::cout << " (skipped " << skipped_host_gen_names.size() << " host generator(s) in "
                << shadow_ms << " ms)";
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
  std::string pch_status = "off";  // "hit", "miss", "off", "skip", "fallback"
  std::string pch_path_used;
  std::string output;
  std::string bitcode_path;
  uint64_t bitcode_bytes = 0;
};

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

  ParsedCompileCmd parsed = buildFastLocalCommand(spec, source_file, opts);
  const std::string direct_cmd = makeDirectCompileCmd(parsed, temp_out_obj);

  auto runDirect = [&](const char* status_tag) {
    res.pch_status = status_tag;
    res.exit_code = runShellCommandInDir(spec.work_dir, direct_cmd, res.output);
    res.ok = (res.exit_code == 0);
  };

  if (!opts.use_pch) {
    runDirect("off");
    return finish();
  }
  if (!parsed.pch_eligible) {
    runDirect("skip");
    return finish();
  }

  const std::string ext = source_file.extension().string();
  const bool is_c = (ext == ".c");
  const bool is_cpp = (ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
                       ext == ".C" || ext == ".c++");
  if (!is_c && !is_cpp) {
    runDirect("skip");
    return finish();
  }

  std::string src_content;
  std::error_code ec;
  fs::path abs_src = fs::weakly_canonical(source_file, ec);
  if (ec) abs_src = fs::absolute(source_file, ec);
  if (!readFileToString(abs_src, src_content)) {
    runDirect("skip");
    return finish();
  }

  PreambleSplit split = splitSourcePreamble(src_content);
  // Skip PCH overhead for tiny files with fewer than 2 #includes or an empty body.
  if (split.include_count < 2 || split.end_offset == 0 || split.end_offset >= src_content.size()) {
    runDirect("skip");
    return finish();
  }

  std::string_view preamble(src_content.data(), split.end_offset);
  std::string_view body(src_content.data() + split.end_offset,
                        src_content.size() - split.end_offset);

  // Resolve absolute compiler path for cache key & freshness mtime.
  fs::path compiler_path(parsed.compiler_unquoted);
  if (compiler_path.is_relative()) {
    if (parsed.compiler_unquoted.find('/') != std::string::npos) {
      compiler_path = fs::path(spec.work_dir) / compiler_path;
    } else if (auto on_path = findExecutableOnPath(parsed.compiler_unquoted)) {
      compiler_path = *on_path;
    }
  }
  fs::path compiler_abs = fs::weakly_canonical(compiler_path, ec);
  if (ec) compiler_abs = compiler_path;

  const std::string src_dir_str = abs_src.parent_path().string();
  const std::string flags_joined = joinShellTokens(parsed.base_flags);

  std::string key_material;
  key_material.reserve(flags_joined.size() + preamble.size() + 256);
  key_material.append("llvmvm-pch-v1\0", 14);
  key_material.append(compiler_abs.string());
  key_material.push_back('\0');
  key_material.append(spec.work_dir);
  key_material.push_back('\0');
  key_material.append(src_dir_str);
  key_material.push_back('\0');
  key_material.append(is_c ? "c" : "c++");
  key_material.push_back('\0');
  key_material.append(flags_joined);
  key_material.push_back('\0');
  key_material.append(preamble);
  const std::string key = sha256Hex(key_material);

  fs::create_directories(pch_dir, ec);
  const fs::path pch_path = pch_dir / (key + ".pch");
  const fs::path dep_path = pch_dir / (key + ".pch.d");
  // Persist the tiny preamble header alongside the .pch because Clang verifies its input
  // header exists on disk when loading `-include-pch`.
  const fs::path preamble_path = pch_dir / (key + (is_c ? ".pch.h" : ".pch.hh"));
  const uint64_t seq = g_tmp_seq.fetch_add(1, std::memory_order_relaxed);
  const std::string unique_tag =
      std::to_string(getpid()) + "-" + std::to_string(seq);
  const fs::path body_tmp = fs::path(tmp_dir) / (unique_tag + ".llvmvm-body" + ext);
  const std::string preamble_tmp = preamble_path.string() + "." + unique_tag + ".tmp";
  const std::string pch_tmp = pch_path.string() + "." + unique_tag + ".tmp";
  const std::string dep_tmp = dep_path.string() + "." + unique_tag + ".tmp";

  auto cleanupTemps = [&]() {
    std::error_code e2;
    fs::remove(preamble_tmp, e2);
    fs::remove(body_tmp, e2);
    fs::remove(pch_tmp, e2);
    fs::remove(dep_tmp, e2);
  };

  auto buildPch = [&](std::string& err_out) -> bool {
    std::error_code e2;
    // Key is SHA-256 of preamble bytes, so avoid bumping mtime if an identical file exists.
    if (!fs::exists(preamble_path, e2)) {
      if (!writeStringToFile(preamble_tmp, preamble)) {
        err_out = "failed to write temporary preamble file";
        return false;
      }
      fs::rename(preamble_tmp, preamble_path, e2);
      if (e2) return false;
    }
    std::string cmd = parsed.compiler_tok;
    if (!flags_joined.empty()) {
      cmd.push_back(' ');
      cmd.append(flags_joined);
    }
    cmd.append(" -iquote ");
    cmd.append(shellQuote(src_dir_str));
    cmd.append(is_c ? " -x c-header" : " -x c++-header");
    cmd.append(" -Xclang -emit-pch");
    if (!is_c) cmd.append(" -fpch-instantiate-templates");
    cmd.append(" -MMD -MF ");
    cmd.append(shellQuote(dep_tmp));
    cmd.append(" -o ");
    cmd.append(shellQuote(pch_tmp));
    cmd.push_back(' ');
    cmd.append(shellQuote(preamble_path.string()));

    int rc = runShellCommandInDir(spec.work_dir, cmd, err_out);
    if (rc != 0) return false;

    fs::rename(dep_tmp, dep_path, e2);
    if (e2) return false;
    fs::rename(pch_tmp, pch_path, e2);
    return !e2;
  };

  bool was_hit = isPchFresh(pch_path, dep_path, spec.work_dir, compiler_abs, parsed.pcm_files);
  if (!was_hit) {
    if (allow_parallel_pch_warmup) {
      // Overlap direct TU compilation with cold PCH emission so wall time is
      // max(T_direct, T_pch) instead of T_pch + T_body (and if PCH fails, zero retry cost).
      bool pch_ok = false;
      std::string pch_err;
      std::thread pch_thread([&]() {
        const auto tp = std::chrono::steady_clock::now();
        pch_ok = buildPch(pch_err);
        res.pch_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp)
                .count();
      });
      const auto tb = std::chrono::steady_clock::now();
      runDirect("miss");
      res.body_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb).count();
      pch_thread.join();
      cleanupTemps();
      if (pch_ok) {
        res.pch_status = "miss";
        res.pch_path_used = pch_path.string();
      } else {
        res.pch_status = "fallback";
      }
      return finish();
    }

    std::string pch_err;
    const auto tp = std::chrono::steady_clock::now();
    const bool pch_ok = buildPch(pch_err);
    res.pch_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
    if (!pch_ok) {
      cleanupTemps();
      // Fall back to direct compilation so any header error is reported cleanly against
      // the original source path and any PCH-specific quirk never breaks a swap.
      const auto tb = std::chrono::steady_clock::now();
      runDirect("fallback");
      res.body_ms =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb).count();
      return finish();
    }
  } else {
    touchAtimeOnly(pch_path);
  }

  // Emit body with `#line <K+1> "<orig>"` so __FILE__/__LINE__ and diagnostics match verbatim.
  const std::string line_file = spec.input_src.empty() ? abs_src.string() : spec.input_src;
  std::string body_with_line;
  body_with_line.reserve(body.size() + line_file.size() + 32);
  body_with_line.append("#line ");
  body_with_line.append(std::to_string(split.line_count + 1));
  body_with_line.append(" \"");
  body_with_line.append(escapeCppString(line_file));
  body_with_line.append("\"\n");
  body_with_line.append(body);
  if (!writeStringToFile(body_tmp, body_with_line)) {
    cleanupTemps();
    runDirect("fallback");
    return finish();
  }

  auto makeBodyCmd = [&]() {
    std::string cmd = parsed.compiler_tok;
    if (!flags_joined.empty()) {
      cmd.push_back(' ');
      cmd.append(flags_joined);
    }
    cmd.append(" -iquote ");
    cmd.append(shellQuote(src_dir_str));
    cmd.append(" -include-pch ");
    cmd.append(shellQuote(pch_path.string()));
    if (!is_c) cmd.append(" -fpch-instantiate-templates");
    cmd.append(is_c ? " -x c -c " : " -x c++ -c ");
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
    // Stale/corrupted PCH detected by Clang; rebuild once and retry.
    std::error_code e2;
    fs::remove(pch_path, e2);
    fs::remove(dep_path, e2);
    fs::remove(preamble_path, e2);
    std::string pch_err;
    if (buildPch(pch_err)) {
      was_hit = false;
      res.exit_code = runShellCommandInDir(spec.work_dir, body_cmd, res.output);
    } else {
      cleanupTemps();
      runDirect("fallback");
      return finish();
    }
  } else if (res.exit_code != 0 && !was_hit && isStalePchCompilerError(res.output)) {
    cleanupTemps();
    runDirect("fallback");
    return finish();
  }

  cleanupTemps();
  res.ok = (res.exit_code == 0);
  res.pch_status = was_hit ? "hit" : "miss";
  if (res.ok) res.pch_path_used = pch_path.string();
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
    return 1;
  }
  if (a == "--no-pch") {
    comp_opts.use_pch = false;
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

bool isSafeRelativeSubpath(const fs::path& p) {
  if (p.empty() || p.is_absolute()) return false;
  for (const auto& part : p) {
    if (part == "..") return false;
  }
  return true;
}

BatchCompileResult compileBatch(const fs::path& out_dir,
                                const std::vector<std::string>& source_files,
                                const FastCompileOptions& comp_opts,
                                CompileDestMode dest_mode,
                                const fs::path& out_obj_dir,
                                bool quiet_stdout) {
  BatchCompileResult out;
  out.mode_name = (comp_opts.mode == BuildMode::Ninja)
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
  if (dest_mode == CompileDestMode::OutObjDir) {
    abs_out_obj_dir = fs::absolute(out_obj_dir, ec).lexically_normal();
    fs::create_directories(abs_out_obj_dir, ec);
    if (ec) {
      out.error_message = "failed to create --out-obj-dir '" + abs_out_obj_dir.string() +
                          "': " + ec.message();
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

  if (comp_opts.mode == BuildMode::Local) {
    const fs::path pch_dir = resolvePchCacheDir(comp_opts);
    const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t nthreads =
        std::min<size_t>(n, comp_opts.jobs > 0 ? comp_opts.jobs : hw);
    bool parallel_pch_warmup = (hw >= 8 && n <= 4 && nthreads * 2 <= hw);
    if (const char* env_pw = std::getenv("LLVMVM_PCH_PARALLEL_WARMUP"); env_pw && *env_pw) {
      parallel_pch_warmup = (std::string_view(env_pw) != "0");
    }

    if (!quiet_stdout) {
      std::cout << "Recompiling " << n << " file(s) locally (jobs=" << nthreads
                << ", pch=" << (comp_opts.use_pch ? "on" : "off")
                << ", split-lto=" << (comp_opts.strip_split_lto ? "off" : "keep") << ")...\n";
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
                out.specs[idx], source_files[idx], stage_objs[idx], tmp_dir, pch_dir, comp_opts,
                parallel_pch_warmup);
          }
        });
      }
      for (auto& w : workers) w.join();
    } else {
      for (size_t i = 0; i < n; ++i) {
        comp_results[i] = compileOneLocal(
            out.specs[i], source_files[i], stage_objs[i], tmp_dir, pch_dir, comp_opts,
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

    if (comp_opts.use_pch && !protected_pchs.empty()) {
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
    } else if (dest_mode == CompileDestMode::OutObjDir) {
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
  bool in_place = true;
  bool explicit_in_place = false;
  bool explicit_out_obj_dir = false;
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

  if (explicit_in_place && explicit_out_obj_dir) {
    emitJsonError("--in-place and --out-obj-dir are mutually exclusive.");
    return 1;
  }
  if (source_files.empty()) {
    emitJsonError("compile requires at least one source file path.");
    return 1;
  }

  // When replacing an object in place for next-boot execution, preserve -fsplit-lto-unit by
  // default so manifests referencing both foo.o#0 and foo.o#1 keep both sub-modules intact.
  if (in_place && !user_set_split_lto) {
    comp_opts.strip_split_lto = false;
  }

  const fs::path out_dir = out_dir_opt.empty() ? fs::path("out/LlvmVm") : fs::path(out_dir_opt);
  const CompileDestMode dest_mode =
      in_place ? CompileDestMode::InPlace : CompileDestMode::OutObjDir;

  auto res = compileBatch(out_dir, source_files, comp_opts, dest_mode, out_obj_dir, json_output);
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
    obj["out_dir"] = res.abs_out_dir;
    obj["compile_ms"] = std::round(res.compile_ms * 100.0) / 100.0;
    obj["files"] = std::move(res.files_json);
    std::cout << json::dump(obj, 2) << "\n";
  } else {
    std::cout << "Compiled " << source_files.size() << " file(s) in " << std::fixed
              << std::setprecision(1) << res.compile_ms << " ms ("
              << (in_place ? "updated in place" : ("written to " + out_obj_dir)) << ").\n";
  }
  return 0;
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
    } else if (a == "--pch") {
      comp_opts.use_pch = true;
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
  if (cmd == "swap") return cmdSwap(args);
  if (cmd == "build-objs") return cmdBuildObjs(args);
  if (cmd == "compile") return cmdCompile(args);
  if (cmd == "compile-and-swap") return cmdCompileAndSwap(args);
  if (cmd == "rollback") return cmdRollback(args);
  if (cmd == "tier") return cmdTier(args);
  if (cmd == "watch") return cmdWatch(args);

  std::cerr << "Unknown command: " << cmd << "\n\n";
  printUsage();
  return 1;
}
