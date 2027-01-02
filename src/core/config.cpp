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
#include <fnmatch.h>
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
  std::string_view base = baseName(file_path);
  const size_t dot = base.rfind('.');
  if (dot != std::string_view::npos) base = base.substr(0, dot);
  std::string norm = toLowerStripUnderscores(base);
  std::string stem = deriveSuiteStem(norm);
  // Require >= 8 chars to avoid broad single-word stems (e.g. "sample", "util").
  return stem.size() >= 8 ? stem : std::string{};
}

namespace {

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

bool isAllWildcards(std::string_view s) {
  for (char c : s) {
    if (c != '*' && c != '?') return false;
  }
  return true;
}

}  // namespace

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

GtestNeedleMatcher buildGtestNeedleMatcher(const std::vector<std::string>& needles) {
  GtestNeedleMatcher m;
  m.raw_needles = needles;
  m.norm_needles.reserve(needles.size() * 2);
  m.boundary_needles.reserve(needles.size());
  for (const auto& n : needles) {
    std::string orig_no_us = stripUnderscores(n);
    std::string norm = toLowerStripUnderscores(n);
    std::string stem = deriveSuiteStem(norm);
    if (!norm.empty()) {
      m.boundary_needles.emplace_back(norm, std::move(orig_no_us));
      m.norm_needles.push_back(std::move(norm));
    }
    if (!stem.empty()) m.norm_needles.push_back(std::move(stem));
  }
  return m;
}

bool GtestNeedleMatcher::matchesPath(std::string_view path) const {
  const std::string path_norm = toLowerStripUnderscores(path);
  for (const auto& n : norm_needles) {
    if (!n.empty() && path_norm.find(n) != std::string::npos) {
      return true;
    }
  }
  const std::string file_stem = deriveTestFileStem(path);
  if (!file_stem.empty()) {
    for (const auto& [lower_n, orig_no_us] : boundary_needles) {
      if (!lower_n.starts_with(file_stem)) continue;
      if (orig_no_us.size() == file_stem.size() ||
          std::isupper(static_cast<unsigned char>(orig_no_us[file_stem.size()])) ||
          std::isdigit(static_cast<unsigned char>(orig_no_us[file_stem.size()]))) {
        return true;
      }
    }
  }
  return false;
}

GtestFilterPathMatcher GtestFilterPathMatcher::compile(std::string_view filter_expr) {
  GtestFilterPathMatcher out;
  filter_expr = trim(filter_expr);
  if (filter_expr.empty()) return out;

  const size_t minus_pos = filter_expr.find('-');
  std::string_view positive = (minus_pos == std::string_view::npos)
                                  ? filter_expr
                                  : filter_expr.substr(0, minus_pos);
  std::string_view negative = (minus_pos == std::string_view::npos)
                                  ? std::string_view{}
                                  : filter_expr.substr(minus_pos + 1);
  positive = trim(positive);
  negative = trim(negative);
  if (positive.empty() && negative.empty()) return out;

  out.empty_ = false;
  if (positive.empty()) {
    // In gtest syntax, "-Foo.*" means "everything except Foo.*".
    out.match_all_positive_ = true;
  } else {
    auto pos_needles = parsePositiveGtestNeedles(positive);
    if (!pos_needles.has_value()) {
      out.match_all_positive_ = true;
    } else {
      out.positive_ = buildGtestNeedleMatcher(*pos_needles);
    }
  }

  if (!negative.empty()) {
    std::vector<std::string> neg_needles;
    size_t pos = 0;
    while (pos <= negative.size()) {
      size_t colon = negative.find(':', pos);
      std::string_view npat = (colon == std::string_view::npos)
                                  ? negative.substr(pos)
                                  : negative.substr(pos, colon - pos);
      npat = trim(npat);
      if (!npat.empty()) {
        const size_t dot = npat.find('.');
        std::string needle;
        bool whole_suite = false;
        if (dot != std::string_view::npos) {
          std::string_view suite_part = npat.substr(0, dot);
          std::string_view test_part = npat.substr(dot + 1);
          // Only whole-suite exclusions (e.g. "-Suite.*" or "-Suite.") drop an entire file;
          // specific test-case exclusions (e.g. "-Suite.FlakyTest") must keep the file hot.
          if (isAllWildcards(test_part)) {
            whole_suite = true;
            needle = longestNonWildcardSegment(suite_part);
          }
        } else {
          whole_suite = true;
          needle = longestNonWildcardSegment(npat);
        }
        if (whole_suite) {
          if (needle.empty()) {
            out.exclude_all_negative_ = true;
            break;
          }
          if (std::find(neg_needles.begin(), neg_needles.end(), needle) == neg_needles.end()) {
            neg_needles.push_back(std::move(needle));
          }
        }
      }
      if (colon == std::string_view::npos) break;
      pos = colon + 1;
    }
    if (!out.exclude_all_negative_ && !neg_needles.empty()) {
      out.negative_ = buildGtestNeedleMatcher(neg_needles);
    }
  }

  return out;
}

bool GtestFilterPathMatcher::matches(std::string_view path) const {
  if (empty_ || exclude_all_negative_) return false;
  const bool pos_hit = match_all_positive_ || positive_.matchesPath(path);
  if (!pos_hit) return false;
  if (!negative_.norm_needles.empty() && negative_.matchesPath(path)) {
    return false;
  }
  return true;
}

bool globMatchPathOrBase(std::string_view pattern, std::string_view path) {
  if (pattern.empty()) return false;
  std::string pat(pattern);
  std::string full(path);
  if (::fnmatch(pat.c_str(), full.c_str(), 0) == 0) return true;
  std::string_view base = baseName(path);
  if (base.size() != path.size()) {
    std::string b(base);
    if (::fnmatch(pat.c_str(), b.c_str(), 0) == 0) return true;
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
