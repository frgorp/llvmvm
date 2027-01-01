#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace llvmvm {

using ModuleId = uint32_t;
using SlotId = uint32_t;
using GenerationId = uint32_t;
using EpochId = uint64_t;

inline constexpr ModuleId kInvalidModuleId = UINT32_MAX;
inline constexpr SlotId kInvalidSlotId = UINT32_MAX;

enum class Tier : uint8_t {
  Tier0Interp = 0,
  Tier1Jit = 1,
  NativeElf = 2,
};

enum class TierPolicy : uint8_t {
  Tier0Only = 0,
  Tier1Only = 1,
  Auto = 2,
};

enum class SymbolKind : uint8_t {
  Unknown = 0,
  Function = 1,
  GlobalVar = 2,
  GlobalConst = 3,
  VTable = 4,
  TypeInfo = 5,
  TLS = 6,
  Alias = 7,
};

enum class LinkageKind : uint8_t {
  External = 0,
  Weak = 1,
  LinkOnceODR = 2,
  WeakODR = 3,
  Common = 4,
  Internal = 5,
  Private = 6,
};

enum class ProcessRole : uint8_t {
  Standalone = 0,
  Browser = 1,
  Renderer = 2,
  Gpu = 3,
  Utility = 4,
  Zygote = 5,
};

inline std::string_view processRoleToString(ProcessRole role) {
  switch (role) {
    case ProcessRole::Standalone: return "standalone";
    case ProcessRole::Browser: return "browser";
    case ProcessRole::Renderer: return "renderer";
    case ProcessRole::Gpu: return "gpu";
    case ProcessRole::Utility: return "utility";
    case ProcessRole::Zygote: return "zygote";
  }
  return "standalone";
}

enum class ErrorCode : uint32_t {
  Ok = 0,
  InvalidArgument,
  NotFound,
  IOError,
  ParseError,
  IndexError,
  LinkError,
  CompileError,
  InterpError,
  LayoutMismatch,
  SignatureMismatch,
  VTableMismatch,
  Unsupported,
  InternalError,
};

struct Error {
  ErrorCode code = ErrorCode::Ok;
  std::string message;

  bool ok() const { return code == ErrorCode::Ok; }
  explicit operator bool() const { return !ok(); }

  static Error success() { return {ErrorCode::Ok, {}}; }
  static Error make(ErrorCode c, std::string msg) {
    return {c, std::move(msg)};
  }
};

template <typename T>
class Result {
 public:
  Result(T val) : storage_(std::move(val)) {}
  Result(Error err) : storage_(std::move(err)) {}

  bool ok() const { return std::holds_alternative<T>(storage_); }
  explicit operator bool() const { return ok(); }

  T& value() & { return std::get<T>(storage_); }
  const T& value() const& { return std::get<T>(storage_); }
  T&& value() && { return std::get<T>(std::move(storage_)); }

  const Error& error() const { return std::get<Error>(storage_); }

 private:
  std::variant<T, Error> storage_;
};

// Hashing & symbol utilities implemented in src/core/
uint64_t xxhash64(const void* data, size_t len, uint64_t seed = 0);
uint64_t xxhash64(std::string_view s, uint64_t seed = 0);
void sha256Raw(const void* data, size_t len, uint8_t out[32]);
std::string sha256Hex(const void* data, size_t len);
std::string sha256Hex(std::string_view s);
std::string bytesToHex(const uint8_t* data, size_t len);
std::string demangleSymbol(std::string_view mangled);

// Canonical local function naming invariant (used by HotswapRewritePass & MetadataStore):
// Address-taken local (static/anonymous) functions receive unique non-colliding canonical names:
//   "<module_id>::<local_name>"
// Versioned body symbols receive:
//   "<canonical_name>$llvmvm_v<generation>"
std::string makeLocalCanonicalName(std::string_view module_id,
                                   std::string_view local_name);
std::string makeVersionedBodyName(std::string_view canonical_name,
                                  GenerationId generation);

}  // namespace llvmvm
