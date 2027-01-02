#pragma once

#include <string>
#include <string_view>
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

Result<std::string> readFileToString(const std::string& path);

}  // namespace llvmvm::util
