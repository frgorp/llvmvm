#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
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

void watchSignalHandler(int) {
  g_stop_watch.store(true, std::memory_order_release);
}

void printUsage() {
  std::cerr
      << "Usage: llvmvm-ctl <command> [options]\n\n"
      << "Commands:\n"
      << "  ps [--session <id>] [--control-dir <dir>] [--json]\n"
      << "      List live llvmvm processes and their role/epoch/swaps.\n\n"
      << "  inspect <pid> [--modules | --symbol <name> | --metadata <mod> | --types [name] | --deps <sym>] [--json]\n"
      << "      Inspect retained metadata, types, symbols, and dependency/inlining graphs.\n\n"
      << "  swap [--pid <pid> | --role <browser|renderer|gpu|utility|zygote|standalone|all>]\n"
      << "       [--session <id>] [--module <id>] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--allow-state-reset] [--force-breaking] [--json] <file.o|file.bc|file.ll> [...]\n"
      << "      Atomically swap one or more bitcode modules into matching live processes.\n\n"
      << "  compile-and-swap [--pid <pid> | --role <role|all>] [--session <id>]\n"
      << "       [--out-dir <out/LlvmVm>] [--module <id>] [--sub-module <N>] [--tier <0|1>]\n"
      << "       [--allow-state-reset] [--force-breaking] [--extra-flag <flag>] [--json] <file.cc>\n"
      << "      Recompile a single TU using Ninja/compile_commands.json (preserving C++20 modules)\n"
      << "      and atomically hotswap all matching live processes.\n\n"
      << "  rollback [--pid <pid> | --role <role|all>] [--session <id>] [--json] <module_id> [generation]\n"
      << "      O(1) atomic rollback of a module to a previous generation (0 = immediate previous).\n\n"
      << "  tier [--pid <pid> | --role <role|all>] [--session <id>] [--json] <symbol_regex> <0|1>\n"
      << "      Dynamically switch matching live functions between Tier 0 interpreter and Tier 1 JIT.\n\n"
      << "  watch [--pid <pid> | --role <role|all>] [--session <id>] [--out-dir <dir>]\n"
      << "       [--allow-state-reset] [--debounce-ms <N>] <file_or_dir> [...]\n"
      << "      Watch source/bitcode files via inotify and auto-run compile-and-swap / swap on save.\n";
}

struct TargetFilter {
  std::optional<int32_t> pid;
  std::string role;
  std::string session;
  std::string control_dir;
  bool json_output = false;
};

std::string buildRpcRequest(int id, const std::string& method, const json::Value& params) {
  json::Value req = json::Value::object();
  req["jsonrpc"] = "2.0";
  req["id"] = id;
  req["method"] = method;
  req["params"] = params;
  return json::dump(req);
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

// ===========================================================================
// Chromium Ninja & compile_commands.json Command Extraction
// ===========================================================================

struct NinjaCompileSpec {
  std::string work_dir;        // e.g. /path/to/chromium/src/out/LlvmVm
  std::string orig_out_obj;    // e.g. obj/base/base/dispatcher.o
  std::string input_src;       // e.g. ../../base/allocator/dispatcher/dispatcher.cc
  std::string command;         // Fully expanded compile command (with ${module_deps_no_self}!)
};

std::string trim(std::string_view sv) {
  size_t b = 0;
  while (b < sv.size() && (sv[b] == ' ' || sv[b] == '\t' || sv[b] == '\r' || sv[b] == '\n')) ++b;
  size_t e = sv.size();
  while (e > b && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n'))
    --e;
  return std::string(sv.substr(b, e - b));
}

// Reads logical lines from a .ninja file, joining `$`-continued lines per Ninja syntax.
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
    // Count trailing '$' characters; odd count means line continuation.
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

bool fileContainsSubstring(const fs::path& p, std::string_view needle) {
  std::ifstream in(p, std::ios::binary);
  if (!in) return false;
  std::string buf((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return buf.find(needle) != std::string::npos;
}

std::optional<NinjaCompileSpec> extractFromSubninja(
    const fs::path& subninja_path,
    const fs::path& out_dir,
    const std::string& rel_from_out,
    const std::string& rel_from_repo,
    const std::string& temp_out_obj,
    const std::unordered_map<std::string, std::string>& rule_cmds,
    const std::unordered_map<std::string, std::string>& global_vars) {
  // Fast pre-filter before full line-by-line parse.
  if (!fileContainsSubstring(subninja_path, rel_from_out) &&
      (rel_from_repo.empty() || !fileContainsSubstring(subninja_path, rel_from_repo))) {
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

    // Parse: build <out>: <rule> <in> [| ...] [|| ...]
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
    // Cut at implicit deps '|' or order-only deps '||'.
    size_t pipe = rhs.find(" | ");
    if (pipe != std::string::npos) rhs = rhs.substr(0, pipe);
    size_t dpipe = rhs.find(" || ");
    if (dpipe != std::string::npos) rhs = rhs.substr(0, dpipe);

    std::istringstream iss(rhs);
    std::string rule_name;
    std::string first_in;
    iss >> rule_name >> first_in;
    if (rule_name.empty() || first_in.empty()) continue;

    // Skip phony/link/alink rules; we want compile rules.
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

    // Collect indented edge-local variable overrides right after this build line.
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

    // Bind ${in} to original source and ${out} to temp_out_obj so BOTH -o ${out} AND
    // -MF ${out}.d write safely to temp dir without corrupting out/LlvmVm/obj/.../*.o!
    edge_vars["in"] = unescaped_in;
    edge_vars["out"] = temp_out_obj;

    // Expand file_vars/edge_vars recursively once in case any variable references another.
    std::string cmd = expandNinjaExpr(rule_it->second, edge_vars, file_vars, global_vars);
    // Second pass in case a file_var itself contained ${label_name} / ${source_name_part}.
    if (cmd.find('$') != std::string::npos) {
      cmd = expandNinjaExpr(cmd, edge_vars, file_vars, global_vars);
    }

    NinjaCompileSpec spec;
    spec.work_dir = out_dir.string();
    spec.orig_out_obj = unescapeNinjaToken(out_part);
    spec.input_src = unescaped_in;
    spec.command = std::move(cmd);
    return spec;
  }

  return std::nullopt;
}

// Replaces `-o <orig>` and `-MF <orig>` with temp output paths in a compile_commands.json command.
std::string rewriteOutputInCommand(const std::string& cmd,
                                   const std::string& temp_out_obj,
                                   std::string* out_orig_obj) {
  // Tokenize carefully preserving quoted strings.
  std::vector<std::string> toks;
  std::string cur;
  char quote_ch = 0;
  for (size_t i = 0; i < cmd.size(); ++i) {
    char c = cmd[i];
    if (quote_ch) {
      cur.push_back(c);
      if (c == quote_ch) quote_ch = 0;
      else if (c == '\\' && quote_ch == '"' && i + 1 < cmd.size()) cur.push_back(cmd[++i]);
    } else if (c == '\'' || c == '"') {
      quote_ch = c;
      cur.push_back(c);
    } else if (c == ' ' || c == '\t') {
      if (!cur.empty()) {
        toks.push_back(std::move(cur));
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) toks.push_back(std::move(cur));

  bool replaced_o = false;
  for (size_t i = 0; i < toks.size(); ++i) {
    if (toks[i] == "-o" && i + 1 < toks.size()) {
      if (out_orig_obj) *out_orig_obj = toks[i + 1];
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

  std::ostringstream oss;
  for (size_t i = 0; i < toks.size(); ++i) {
    if (i > 0) oss << ' ';
    oss << toks[i];
  }
  return oss.str();
}

Result<NinjaCompileSpec> findCompileCommand(const fs::path& out_dir,
                                            const fs::path& source_file,
                                            const std::string& temp_out_obj) {
  std::error_code ec;
  fs::path abs_out = fs::weakly_canonical(out_dir, ec);
  if (ec) abs_out = fs::absolute(out_dir, ec);
  fs::path abs_src = fs::weakly_canonical(source_file, ec);
  if (ec) abs_src = fs::absolute(source_file, ec);

  // 1. Check compile_commands.json if present in out_dir.
  fs::path compdb = abs_out / "compile_commands.json";
  if (fs::exists(compdb, ec)) {
    std::ifstream f(compdb);
    if (f) {
      std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      auto parsed = json::parse(content);
      if (parsed.ok() && parsed.value().isArray()) {
        for (const auto& entry : parsed.value().asArray()) {
          if (!entry.isObject()) continue;
          const auto* file_v = entry.get("file");
          const auto* dir_v = entry.get("directory");
          if (!file_v || !file_v->isString() || !dir_v || !dir_v->isString()) continue;
          fs::path entry_file(file_v->asString());
          if (entry_file.is_relative()) entry_file = fs::path(dir_v->asString()) / entry_file;
          fs::path norm_entry = fs::weakly_canonical(entry_file, ec);
          if (ec) norm_entry = entry_file.lexically_normal();
          if (norm_entry != abs_src && entry_file.lexically_normal() != abs_src) continue;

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
            NinjaCompileSpec spec;
            spec.work_dir = dir_v->asString();
            spec.input_src = file_v->asString();
            spec.command = rewriteOutputInCommand(raw_cmd, temp_out_obj, &spec.orig_out_obj);
            return spec;
          }
        }
      }
    }
  }

  // 2. Parse Ninja rules from toolchain.ninja & build.ninja (Chromium out/LlvmVm layout).
  fs::path build_ninja = abs_out / "build.ninja";
  if (!fs::exists(build_ninja, ec)) {
    return Error::make(ErrorCode::NotFound,
                       "neither compile_commands.json nor build.ninja found in '" +
                           abs_out.string() + "'");
  }

  std::unordered_map<std::string, std::string> rule_cmds;
  std::unordered_map<std::string, std::string> global_vars;
  fs::path toolchain_ninja = abs_out / "toolchain.ninja";
  if (fs::exists(toolchain_ninja, ec)) {
    parseRulesFromNinja(toolchain_ninja, rule_cmds, global_vars);
  }
  parseRulesFromNinja(build_ninja, rule_cmds, global_vars);

  std::string rel_from_out = fs::relative(abs_src, abs_out, ec).lexically_normal().string();
  if (ec || rel_from_out.empty()) rel_from_out = source_file.string();

  // Strip leading "../" segments to obtain repo-relative path (e.g. "base/debug/alias.cc").
  std::string rel_from_repo = rel_from_out;
  while (rel_from_repo.starts_with("../")) rel_from_repo.erase(0, 3);
  while (rel_from_repo.starts_with("./")) rel_from_repo.erase(0, 2);

  // 2a. Fast-path: check build.ninja directly first (small projects / CMake Ninja).
  if (auto spec = extractFromSubninja(build_ninja, abs_out, rel_from_out, rel_from_repo,
                                      temp_out_obj, rule_cmds, global_vars)) {
    return *spec;
  }

  // 2b. Fast-path for Chromium: walk obj/<parent_dir>/*.ninja up to obj/ (~1-5ms!).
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
                                            temp_out_obj, rule_cmds, global_vars)) {
          return *spec;
        }
      }
    }
    if (dir_cursor.empty() || dir_cursor == dir_cursor.parent_path()) break;
    dir_cursor = dir_cursor.parent_path();
  }

  // 2c. Full fallback: scan all subninjas referenced by build.ninja (and toolchain.ninja).
  std::vector<fs::path> subninjas;
  auto collectSubninjas = [&](const fs::path& nf) {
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
  collectSubninjas(build_ninja);
  if (fs::exists(toolchain_ninja, ec)) collectSubninjas(toolchain_ninja);

  for (const auto& sub : subninjas) {
    if (!checked.insert(sub).second) continue;
    if (auto spec = extractFromSubninja(sub, abs_out, rel_from_out, rel_from_repo,
                                        temp_out_obj, rule_cmds, global_vars)) {
      return *spec;
    }
  }

  return Error::make(ErrorCode::NotFound,
                     "could not locate Ninja build rule for '" + source_file.string() +
                         "' in '" + abs_out.string() + "'");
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

  auto resp = ControlClient::sendRequest(target.socket_path,
                                         buildRpcRequest(1, "inspect", params));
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

int executeSwapAgainstTargets(const std::vector<ProcessDescriptor>& targets,
                              const std::vector<SwapModuleInput>& inputs,
                              bool allow_state_reset,
                              bool force_breaking,
                              std::optional<int> tier_opt,
                              bool json_output) {
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm processes found.\n";
    return 1;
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
  params["allow_state_reset"] = allow_state_reset;
  params["force_breaking"] = force_breaking;
  if (tier_opt.has_value()) params["tier"] = *tier_opt;

  const std::string req = buildRpcRequest(1, "swap", params);
  bool all_ok = true;
  json::Value results_arr = json::Value::array();

  for (const auto& t : targets) {
    auto resp = ControlClient::sendRequest(t.socket_path, req, 120000);
    if (!resp.ok()) {
      all_ok = false;
      if (json_output) {
        json::Value r = json::Value::object();
        r["pid"] = t.pid;
        r["role"] = std::string(processRoleToString(t.role));
        r["ok"] = false;
        r["error"] = resp.error().message;
        results_arr.asArrayMut().push_back(std::move(r));
      } else {
        std::cerr << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] RPC failed: " << resp.error().message << "\n";
      }
      continue;
    }

    auto parsed = json::parse(resp.value());
    if (!parsed.ok() || !parsed.value().isObject()) {
      all_ok = false;
      std::cerr << "[pid " << t.pid << "] invalid JSON response\n";
      continue;
    }
    if (const auto* err = parsed.value().get("error")) {
      all_ok = false;
      if (json_output) {
        json::Value r = json::Value::object();
        r["pid"] = t.pid;
        r["role"] = std::string(processRoleToString(t.role));
        r["ok"] = false;
        r["error"] = *err;
        results_arr.asArrayMut().push_back(std::move(r));
      } else {
        std::cerr << "[pid " << t.pid << "] error: " << json::dump(*err) << "\n";
      }
      continue;
    }

    const auto* res = parsed.value().get("result");
    const bool ok = res && res->get("ok") && res->get("ok")->asBool();
    if (!ok) all_ok = false;

    if (json_output) {
      json::Value r = res ? *res : json::Value::object();
      r["pid"] = t.pid;
      r["role"] = std::string(processRoleToString(t.role));
      results_arr.asArrayMut().push_back(std::move(r));
    } else {
      if (ok) {
        uint64_t ep = res->get("new_epoch") ? res->get("new_epoch")->asUint() : 0;
        size_t nsyms = res->get("swapped_symbols") ? res->get("swapped_symbols")->asArray().size() : 0;
        std::string mods_str;
        if (const auto* sm = res->get("swapped_modules"); sm && sm->isArray()) {
          for (size_t i = 0; i < sm->asArray().size(); ++i) {
            if (i > 0) mods_str += ",";
            mods_str += sm->asArray()[i].asString();
          }
        }
        std::cout << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] swap OK: epoch=" << ep << ", symbols=" << nsyms
                  << (mods_str.empty() ? "" : (", modules=" + mods_str)) << "\n";
      } else {
        std::string msg = (res && res->get("error_message"))
                              ? res->get("error_message")->asString()
                              : "swap rejected";
        std::cerr << "[pid " << t.pid << " (" << processRoleToString(t.role)
                  << ")] swap REJECTED: " << msg << "\n";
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

  if (json_output) {
    std::cout << json::dump(results_arr, 2) << "\n";
  }
  return all_ok ? 0 : 1;
}

int cmdSwap(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string module_id;
  uint32_t sub_mod = 0;
  bool pin_sub_mod = false;
  bool allow_state_reset = false;
  bool force_breaking = false;
  std::optional<int> tier_opt;
  std::vector<std::string> files;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (args[i] == "--module" && i + 1 < args.size()) module_id = args[++i];
    else if (args[i] == "--sub-module" && i + 1 < args.size()) {
      sub_mod = static_cast<uint32_t>(std::stoul(args[++i]));
      pin_sub_mod = true;
    }
    else if (args[i] == "--tier" && i + 1 < args.size()) tier_opt = std::stoi(args[++i]);
    else if (args[i] == "--allow-state-reset") allow_state_reset = true;
    else if (args[i] == "--force-breaking") force_breaking = true;
    else if (args[i] == "--json") filter.json_output = true;
    else if (!args[i].starts_with("-")) files.push_back(args[i]);
  }

  if (files.empty()) {
    std::cerr << "Error: swap requires at least one bitcode/IR file (.o/.bc/.ll).\n";
    return 1;
  }

  std::vector<SwapModuleInput> inputs;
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
    if (files.size() == 1 && !module_id.empty()) in.module_id = module_id;
    inputs.push_back(std::move(in));
  }

  auto targets = resolveTargets(filter);
  return executeSwapAgainstTargets(targets, inputs, allow_state_reset, force_breaking,
                                   tier_opt, filter.json_output);
}

int executeCompileAndSwap(const TargetFilter& filter,
                          const std::string& out_dir_opt,
                          const std::string& source_file,
                          const std::string& module_id_override,
                          uint32_t sub_mod,
                          bool pin_sub_mod,
                          bool allow_state_reset,
                          bool force_breaking,
                          std::optional<int> tier_opt,
                          const std::vector<std::string>& extra_flags) {
  auto targets = resolveTargets(filter);
  if (targets.empty()) {
    std::cerr << "Error: no matching live llvmvm processes found.\n";
    return 1;
  }

  fs::path out_dir = out_dir_opt;
  if (out_dir.empty()) {
    // Auto-detect from target's manifest_path directory (e.g. out/LlvmVm/chrome-vm.llvmvm.manifest).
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

  // Write recompiled bitcode .o to a private temp directory so we NEVER clobber
  // live mmap'd .o files inside out/LlvmVm/!
  const std::string tmp_dir =
      "/tmp/llvmvm-hotswap-" + std::to_string(static_cast<unsigned long>(getuid()));
  std::error_code ec;
  fs::create_directories(tmp_dir, ec);
  const auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count();
  std::string stem = fs::path(source_file).stem().string();
  const std::string temp_out_obj =
      tmp_dir + "/" + stem + "-" + std::to_string(getpid()) + "-" + std::to_string(ts) + ".o";

  auto spec_res = findCompileCommand(out_dir, source_file, temp_out_obj);
  if (!spec_res.ok()) {
    std::cerr << "Error: " << spec_res.error().message << "\n";
    return 1;
  }
  auto spec = std::move(spec_res.value());
  for (const auto& fl : extra_flags) {
    spec.command.push_back(' ');
    spec.command.append(fl);
  }

  if (!filter.json_output) {
    std::cout << "Recompiling " << source_file << " -> " << temp_out_obj << " ...\n";
  }
  std::string compiler_out;
  auto t0 = std::chrono::steady_clock::now();
  int rc = runShellCommandInDir(spec.work_dir, spec.command, compiler_out);
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0)
                .count();
  if (rc != 0) {
    std::cerr << "Compilation failed (exit " << rc << "):\n" << compiler_out << "\n";
    return 1;
  }
  if (!filter.json_output) {
    std::cout << "Compiled in " << ms << " ms. Broadcasting atomic swap to "
              << targets.size() << " process(es)...\n";
  }

  SwapModuleInput in;
  in.bitcode_path = temp_out_obj;
  in.sub_module_index = sub_mod;
  in.pin_sub_module = pin_sub_mod;
  if (!module_id_override.empty()) {
    in.module_id = module_id_override;
  } else if (!spec.orig_out_obj.empty()) {
    in.module_id = spec.orig_out_obj + "#" + std::to_string(sub_mod);
  }

  return executeSwapAgainstTargets(targets, {in}, allow_state_reset, force_breaking,
                                   tier_opt, filter.json_output);
}

int cmdCompileAndSwap(const std::vector<std::string>& args) {
  TargetFilter filter;
  std::string out_dir;
  std::string module_id;
  uint32_t sub_mod = 0;
  bool pin_sub_mod = false;
  bool allow_state_reset = false;
  bool force_breaking = false;
  std::optional<int> tier_opt;
  std::vector<std::string> extra_flags;
  std::string source_file;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (args[i] == "--out-dir" && i + 1 < args.size()) out_dir = args[++i];
    else if (args[i] == "--module" && i + 1 < args.size()) module_id = args[++i];
    else if (args[i] == "--sub-module" && i + 1 < args.size()) {
      sub_mod = static_cast<uint32_t>(std::stoul(args[++i]));
      pin_sub_mod = true;
    }
    else if (args[i] == "--tier" && i + 1 < args.size()) tier_opt = std::stoi(args[++i]);
    else if (args[i] == "--allow-state-reset") allow_state_reset = true;
    else if (args[i] == "--force-breaking") force_breaking = true;
    else if (args[i] == "--extra-flag" && i + 1 < args.size()) extra_flags.push_back(args[++i]);
    else if (args[i] == "--json") filter.json_output = true;
    else if (!args[i].starts_with("-") && source_file.empty()) source_file = args[i];
  }

  if (source_file.empty()) {
    std::cerr << "Error: compile-and-swap requires a source file path.\n";
    return 1;
  }

  return executeCompileAndSwap(filter, out_dir, source_file, module_id, sub_mod, pin_sub_mod,
                               allow_state_reset, force_breaking, tier_opt, extra_flags);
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

  bool all_ok = true;
  json::Value results = json::Value::array();
  for (const auto& t : targets) {
    auto resp = ControlClient::sendRequest(t.socket_path, req);
    if (!resp.ok()) {
      all_ok = false;
      std::cerr << "[pid " << t.pid << "] RPC failed: " << resp.error().message << "\n";
      continue;
    }
    auto parsed = json::parse(resp.value());
    const auto* res = (parsed.ok() && parsed.value().isObject()) ? parsed.value().get("result") : nullptr;
    const bool ok = res && res->get("ok") && res->get("ok")->asBool();
    if (!ok) all_ok = false;

    if (filter.json_output) {
      json::Value r = res ? *res : json::Value::object();
      r["pid"] = t.pid;
      results.asArrayMut().push_back(std::move(r));
    } else if (ok) {
      uint64_t ep = res->get("new_epoch") ? res->get("new_epoch")->asUint() : 0;
      std::cout << "[pid " << t.pid << " (" << processRoleToString(t.role)
                << ")] rollback OK: epoch=" << ep << "\n";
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

  bool all_ok = true;
  json::Value results = json::Value::array();
  for (const auto& t : targets) {
    auto resp = ControlClient::sendRequest(t.socket_path, req);
    if (!resp.ok()) {
      all_ok = false;
      std::cerr << "[pid " << t.pid << "] RPC failed: " << resp.error().message << "\n";
      continue;
    }
    auto parsed = json::parse(resp.value());
    const auto* res = (parsed.ok() && parsed.value().isObject()) ? parsed.value().get("result") : nullptr;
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
  std::string out_dir;
  bool allow_state_reset = false;
  int debounce_ms = 150;
  std::vector<std::string> paths;

  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--pid" && i + 1 < args.size()) filter.pid = std::stoi(args[++i]);
    else if (args[i] == "--role" && i + 1 < args.size()) filter.role = args[++i];
    else if (args[i] == "--session" && i + 1 < args.size()) filter.session = args[++i];
    else if (args[i] == "--control-dir" && i + 1 < args.size()) filter.control_dir = args[++i];
    else if (args[i] == "--out-dir" && i + 1 < args.size()) out_dir = args[++i];
    else if (args[i] == "--allow-state-reset") allow_state_reset = true;
    else if (args[i] == "--debounce-ms" && i + 1 < args.size()) debounce_ms = std::stoi(args[++i]);
    else if (!args[i].starts_with("-")) paths.push_back(args[i]);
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

  // Watch directories (and parent dirs of explicitly watched files so atomic editor
  // save-via-rename triggers IN_MOVED_TO / IN_CLOSE_WRITE cleanly).
  std::unordered_map<int, fs::path> wd_to_dir;
  std::unordered_map<std::string, std::set<std::string>> dir_file_filters;  // empty set = all files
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
      dir_file_filters[dir_key].clear();  // Watch whole directory.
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
    std::vector<std::string> ready;
    for (const auto& [file, ts] : pending) {
      if (std::chrono::duration_cast<std::chrono::milliseconds>(now - ts).count() >= debounce_ms) {
        ready.push_back(file);
      }
    }
    for (const auto& file : ready) {
      pending.erase(file);
      std::string ext = fs::path(file).extension().string();
      std::cout << "\n[watch] change detected: " << file << "\n";
      if (isBitcodeOrIrExt(ext)) {
        auto targets = resolveTargets(filter);
        SwapModuleInput in;
        in.bitcode_path = file;
        executeSwapAgainstTargets(targets, {in}, allow_state_reset, false, std::nullopt, false);
      } else if (isSourceExt(ext)) {
        executeCompileAndSwap(filter, out_dir, file, "", 0, false, allow_state_reset, false,
                              std::nullopt, {});
      }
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
  if (cmd == "swap") return cmdSwap(args);
  if (cmd == "compile-and-swap") return cmdCompileAndSwap(args);
  if (cmd == "rollback") return cmdRollback(args);
  if (cmd == "tier") return cmdTier(args);
  if (cmd == "watch") return cmdWatch(args);

  std::cerr << "Unknown command: " << cmd << "\n\n";
  printUsage();
  return 1;
}
