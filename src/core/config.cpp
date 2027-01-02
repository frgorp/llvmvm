#include "llvmvm/core/config.h"
#include "llvmvm/core/logging.h"
#include "llvmvm/core/util.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <pwd.h>
#include <unistd.h>

namespace llvmvm {

namespace {

LogLevel parseEnvLogLevel() {
  const char* env = std::getenv("LLVMVM_LOG_LEVEL");
  if (!env || !*env) return LogLevel::Warn;
  std::string v(env);
  std::transform(v.begin(), v.end(), v.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  if (v == "debug" || v == "3") return LogLevel::Debug;
  if (v == "info" || v == "2") return LogLevel::Info;
  if (v == "warn" || v == "warning" || v == "1") return LogLevel::Warn;
  if (v == "error" || v == "0") return LogLevel::Error;
  return LogLevel::Warn;
}

std::atomic<uint8_t>& logLevelStorage() {
  static std::atomic<uint8_t> lvl{static_cast<uint8_t>(parseEnvLogLevel())};
  return lvl;
}

std::mutex& logMutex() {
  static std::mutex mu;
  return mu;
}

const char* levelTag(LogLevel level) {
  switch (level) {
    case LogLevel::Error: return "ERROR";
    case LogLevel::Warn:  return "WARN ";
    case LogLevel::Info:  return "INFO ";
    case LogLevel::Debug: return "DEBUG";
  }
  return "INFO ";
}

}  // namespace

void setLogLevel(LogLevel level) {
  logLevelStorage().store(static_cast<uint8_t>(level), std::memory_order_relaxed);
}

LogLevel getLogLevel() {
  return static_cast<LogLevel>(logLevelStorage().load(std::memory_order_relaxed));
}

bool isLogEnabled(LogLevel level) {
  return static_cast<uint8_t>(level) <= logLevelStorage().load(std::memory_order_relaxed);
}

void writeLogLine(LogLevel level, std::string_view component, std::string_view msg) {
  auto now = std::chrono::steady_clock::now().time_since_epoch();
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
  std::lock_guard<std::mutex> lock(logMutex());
  std::fprintf(stderr, "[llvmvm %s %lld.%03lld %.*s] %.*s\n",
               levelTag(level),
               static_cast<long long>(ms / 1000),
               static_cast<long long>(ms % 1000),
               static_cast<int>(component.size()), component.data(),
               static_cast<int>(msg.size()), msg.data());
  std::fflush(stderr);
}

ProcessRole detectProcessRole(const std::vector<std::string>& argv,
                              bool is_chrome_launcher) {
  for (size_t i = 0; i < argv.size(); ++i) {
    const std::string& arg = argv[i];
    std::string type_val;
    if (arg.rfind("--type=", 0) == 0) {
      type_val = arg.substr(7);
    } else if (arg == "--type" && i + 1 < argv.size()) {
      type_val = argv[++i];
    } else {
      continue;
    }

    if (type_val == "renderer") return ProcessRole::Renderer;
    if (type_val == "gpu-process") return ProcessRole::Gpu;
    if (type_val == "utility") return ProcessRole::Utility;
    if (type_val == "zygote") return ProcessRole::Zygote;
    if (!type_val.empty()) return ProcessRole::Utility;
  }
  return is_chrome_launcher ? ProcessRole::Browser : ProcessRole::Standalone;
}

std::string defaultObjectCacheDir() {
  if (const char* env = std::getenv("LLVMVM_CACHE_DIR"); env && *env) return env;
  if (const char* xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg) {
    return std::string(xdg) + "/llvmvm/objcache";
  }
  if (const char* home = std::getenv("HOME"); home && *home) {
    return std::string(home) + "/.cache/llvmvm/objcache";
  }
  if (struct passwd* pw = getpwuid(getuid()); pw && pw->pw_dir && *pw->pw_dir) {
    return std::string(pw->pw_dir) + "/.cache/llvmvm/objcache";
  }
  return "/tmp/llvmvm-" + std::to_string(static_cast<unsigned long>(getuid())) + "/objcache";
}

std::string defaultControlBaseDir() {
  if (const char* env = std::getenv("LLVMVM_CONTROL_DIR"); env && *env) return env;
  if (const char* xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && *xdg) {
    return std::string(xdg) + "/llvmvm";
  }
  return "/tmp/llvmvm-" + std::to_string(static_cast<unsigned long>(getuid()));
}

namespace util {

std::string_view trim(std::string_view s) {
  size_t b = 0;
  while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
  size_t e = s.size();
  while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
  return s.substr(b, e - b);
}

std::vector<std::string> splitWhitespace(std::string_view s) {
  std::vector<std::string> out;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size()) break;
    size_t start = i;
    while (i < s.size() && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    out.emplace_back(s.substr(start, i - start));
  }
  return out;
}

std::vector<std::string> splitChar(std::string_view s, char delim) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t next = s.find(delim, pos);
    if (next == std::string_view::npos) {
      out.emplace_back(s.substr(pos));
      break;
    }
    out.emplace_back(s.substr(pos, next - pos));
    pos = next + 1;
  }
  return out;
}

std::vector<std::string> tokenizeShellArgs(std::string_view text) {
  std::vector<std::string> tokens;
  std::string cur;
  bool in_token = false;
  bool in_single = false;
  bool in_double = false;

  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (in_single) {
      if (c == '\'') {
        in_single = false;
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (in_double) {
      if (c == '"') {
        in_double = false;
      } else if (c == '\\' && i + 1 < text.size()) {
        char next = text[i + 1];
        if (next == '"' || next == '\\' || next == '$' || next == '`') {
          cur.push_back(next);
          ++i;
        } else if (next == '\n') {
          ++i;
        } else {
          cur.push_back(c);
        }
      } else {
        cur.push_back(c);
      }
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (in_token) {
        tokens.push_back(std::move(cur));
        cur.clear();
        in_token = false;
      }
      continue;
    }
    in_token = true;
    if (c == '\'') {
      in_single = true;
    } else if (c == '"') {
      in_double = true;
    } else if (c == '\\' && i + 1 < text.size()) {
      char next = text[++i];
      if (next != '\n') cur.push_back(next);
    } else {
      cur.push_back(c);
    }
  }
  if (in_token) {
    tokens.push_back(std::move(cur));
  }
  return tokens;
}

std::string normalizePath(std::string_view path) {
  if (path.empty()) return {};
  std::filesystem::path p(path);
  std::string norm = p.lexically_normal().generic_string();
  // Strip leading "./" when followed by a sub-path (e.g., "./foo.o" -> "foo.o")
  while (norm.size() > 2 && norm[0] == '.' && norm[1] == '/') {
    norm.erase(0, 2);
  }
  // Remove trailing slash except for "/"
  while (norm.size() > 1 && norm.back() == '/') {
    norm.pop_back();
  }
  return norm;
}

std::string resolvePath(std::string_view base_dir, std::string_view path) {
  if (path.empty()) return {};
  std::filesystem::path p(path);
  if (p.is_absolute() || base_dir.empty()) {
    return normalizePath(path);
  }
  std::filesystem::path combined = std::filesystem::path(base_dir) / p;
  return normalizePath(combined.generic_string());
}

std::string makeRelativeIfUnder(std::string_view base_dir, std::string_view path) {
  std::string norm_path = normalizePath(path);
  if (base_dir.empty()) return norm_path;
  std::string norm_base = normalizePath(base_dir);
  if (norm_path == norm_base) return ".";
  if (norm_path.size() > norm_base.size() &&
      norm_path.compare(0, norm_base.size(), norm_base) == 0 &&
      norm_path[norm_base.size()] == '/') {
    return norm_path.substr(norm_base.size() + 1);
  }
  return norm_path;
}

std::string parentDir(std::string_view path) {
  std::filesystem::path p(path);
  auto parent = p.parent_path();
  return parent.empty() ? std::string(".") : parent.generic_string();
}

std::string_view baseName(std::string_view path) {
  size_t pos = path.find_last_of('/');
  if (pos == std::string_view::npos) return path;
  return path.substr(pos + 1);
}

bool startsWith(std::string_view s, std::string_view prefix) {
  return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool endsWith(std::string_view s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool isTestRegistrationPath(std::string_view path) {
  std::string lower;
  lower.reserve(path.size());
  for (unsigned char c : path) {
    lower.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a')
                                           : static_cast<char>(c));
  }
  static constexpr std::string_view kSuffixes[] = {
      "_unittest.o", "_unittest.bc", "_unittest.ll",
      "_unittests.o", "_unittests.bc", "_unittests.ll",
      "_browsertest.o", "_browsertest.bc", "_browsertest.ll",
      "_browsertests.o", "_browsertests.bc", "_browsertests.ll",
      "_apitest.o", "_apitest.bc", "_apitest.ll",
      "_apitests.o", "_apitests.bc", "_apitests.ll",
      "_interactive_uitest.o", "_interactive_uitest.bc", "_interactive_uitest.ll",
      "_perf_test.o", "_perf_test.bc", "_perf_test.ll",
      "_perftest.o", "_perftest.bc", "_perftest.ll",
      "_pixeltest.o", "_pixeltest.bc", "_pixeltest.ll",
      "_datatest.o", "_datatest.bc", "_datatest.ll",
      "_test.o", "_test.bc", "_test.ll",
      "_tests.o", "_tests.bc", "_tests.ll",
  };
  for (std::string_view suf : kSuffixes) {
    if (endsWith(lower, suf)) return true;
  }
  return false;
}

Result<std::string> readFileToString(const std::string& path) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    return Error::make(ErrorCode::IOError,
                       "Failed to open file '" + path + "': " + std::strerror(errno));
  }
  auto size = ifs.tellg();
  if (size < 0) {
    return Error::make(ErrorCode::IOError, "Failed to determine size of '" + path + "'");
  }
  std::string out(static_cast<size_t>(size), '\0');
  ifs.seekg(0, std::ios::beg);
  if (size > 0 && !ifs.read(out.data(), size)) {
    return Error::make(ErrorCode::IOError, "Failed to read file '" + path + "'");
  }
  return out;
}

}  // namespace util

}  // namespace llvmvm
