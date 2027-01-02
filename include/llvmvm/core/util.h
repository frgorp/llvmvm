#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm::util {

std::string_view trim(std::string_view s);
std::vector<std::string> splitWhitespace(std::string_view s);
std::vector<std::string> splitChar(std::string_view s, char delim);
std::vector<std::string> tokenizeShellArgs(std::string_view text);

// Lexically normalizes a path while preserving relative structure and cleaning redundant "./"
// and "a/../b" components without requiring the target to exist on disk.
std::string normalizePath(std::string_view path);

// Resolves `path` against `base_dir` if `path` is relative, then lexically normalizes.
std::string resolvePath(std::string_view base_dir, std::string_view path);

// Strips `base_dir` prefix if `path` is under `base_dir`, returning a clean relative path;
// otherwise returns the normalized path.
std::string makeRelativeIfUnder(std::string_view base_dir, std::string_view path);

// Returns parent directory of `path` (or "." if none).
std::string parentDir(std::string_view path);

// Returns filename component of `path`.
std::string_view baseName(std::string_view path);

bool startsWith(std::string_view s, std::string_view prefix);
bool endsWith(std::string_view s, std::string_view suffix);

// Returns true for unit/browser/perf/data test-registration object/bitcode paths
// (excluding `*_fuzztest.*` and hyphenated `*-test.*` runtime helpers).
bool isTestRegistrationPath(std::string_view path);

// Lowercases ASCII bytes and removes underscores.
std::string toLowerStripUnderscores(std::string_view s);

// Removes underscores while preserving ASCII case.
std::string stripUnderscores(std::string_view s);

// Strips trailing gtest suite suffixes (e.g. "PrefetchServiceTest" -> "prefetchservice").
std::string deriveSuiteStem(std::string_view lower_no_underscore);

// Extracts the normalized basename stem of a test-registration object/bitcode path
// (e.g. "obj/.../foo_util_unittest.o" -> "fooutil"), returning empty if stem < 8 chars.
std::string deriveTestFileStem(std::string_view file_path);

// Precompiled matcher for positive gtest filter needles (shared by ctor pruning and build-objs).
struct GtestNeedleMatcher {
  std::vector<std::string> raw_needles;
  std::vector<std::string> norm_needles;
  std::vector<std::pair<std::string, std::string>> boundary_needles;

  bool matchesPath(std::string_view path) const;
};

// Extracts positive gtest filter needles (before the first '-'). Returns nullopt if empty
// or if any positive pattern lacks a >= 3 char literal segment (e.g. "*" or "*.*").
std::optional<std::vector<std::string>> parsePositiveGtestNeedles(
    std::string_view filter_expr);

// Builds a GtestNeedleMatcher from positive needles.
GtestNeedleMatcher buildGtestNeedleMatcher(const std::vector<std::string>& needles);

// Matches a gtest filter expression (':'-separated positive patterns and optional '-'
// whole-suite negative exclusions) against a test-registration object/bitcode path.
// Specific test-case negative patterns (e.g. "-Suite.SingleTest") do not exclude the file.
class GtestFilterPathMatcher {
 public:
  static GtestFilterPathMatcher compile(std::string_view filter_expr);
  bool empty() const { return empty_; }
  bool matches(std::string_view path) const;

 private:
  bool empty_ = true;
  bool match_all_positive_ = false;
  GtestNeedleMatcher positive_;
  bool exclude_all_negative_ = false;
  GtestNeedleMatcher negative_;
};

// Matches a shell-style glob pattern (*, ?, [...]) against either the full path or its
// basename. `*` matches across `/`.
bool globMatchPathOrBase(std::string_view pattern, std::string_view path);

Result<std::string> readFileToString(const std::string& path);

}  // namespace llvmvm::util
