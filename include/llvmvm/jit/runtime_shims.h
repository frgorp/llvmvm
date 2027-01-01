#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"

namespace llvmvm::jit {

namespace detail {
struct TransparentStrHash {
  using is_transparent = void;
  size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
};
struct TransparentStrEq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept {
    return a == b;
  }
};
template <typename V>
using TransparentStrMap =
    std::unordered_map<std::string, V, TransparentStrHash, TransparentStrEq>;
}  // namespace detail

// Manages explicit dlopen(..., RTLD_LOCAL) handles for the guest program's declared
// shared libraries (-l<lib> / explicit .so paths) without leaking host `libLLVM-23.so`
// dependencies (zlib, zstd, libxml2) into guest symbol resolution.
class ExternalLibraryPool {
 public:
  ExternalLibraryPool() = default;
  ~ExternalLibraryPool();

  ExternalLibraryPool(const ExternalLibraryPool&) = delete;
  ExternalLibraryPool& operator=(const ExternalLibraryPool&) = delete;

  void setOriginDir(std::string origin_dir);
  void addRPath(std::string rpath);

  // Loads a library name ("X11", "libGLESv2.so", "/path/to/foo.so") with RTLD_LOCAL.
  Error loadLibrary(std::string_view lib_spec);

  // Resolves a symbol (handling optional `.symver` suffix `name@VERSION` via dlvsym)
  // across the guest external library pool and libc/libm/libpthread/libdl/libgcc_s.
  void* resolveSymbol(std::string_view name) const;

  // Resolves specifically from libc / system libraries (used by RTLD_NEXT shim!).
  void* resolveNextSystemSymbol(std::string_view name) const;

 private:
  std::string expandOrigin(std::string_view path) const;
  void ensureSystemLibsLoaded() const;

  std::string origin_dir_;
  std::vector<std::string> rpaths_;
  mutable std::mutex mu_;
  std::vector<void*> handles_;
  std::vector<std::string> loaded_names_;
  mutable bool system_libs_loaded_ = false;
  mutable std::vector<void*> system_handles_;
  mutable detail::TransparentStrMap<void*> resolved_cache_;
};

// Provides all Linux/glibc/Chromium runtime interposition & ABI shims:
// - EmulatedTLS (`__emutls_get_address` backed by pthread_key per-thread table)
// - `vm_dlopen` / `vm_dlsym` / `vm_dlvsym` (fixing RTLD_NEXT for Chrome's localtime/getaddrinfo
//   sandbox overrides and searching guest VM symbols first for RTLD_DEFAULT / dlopen(NULL))
// - Guest `__dso_handle` + `__cxa_atexit` / `atexit` LIFO destructor tracking
// - Virtual `/proc/self/exe` (`readlink`/`readlinkat`) & self-`execve` interposition
// - Custom ELF section `__start_<sec>` / `__stop_<sec>` boundary synthesis
// - Weak-undefined symbol resolution -> nullptr
class RuntimeShims {
 public:
  // Callback to look up/materialize a symbol inside the guest VM (returns canonical addr).
  using GuestLookupFn = std::function<void*(std::string_view symbol_name)>;

  RuntimeShims() = default;
  ~RuntimeShims();

  Error initialize(const VMConfig& cfg, GuestLookupFn guest_lookup);

  ExternalLibraryPool& externalLibs() { return ext_libs_; }
  const ExternalLibraryPool& externalLibs() const { return ext_libs_; }

  // Returns built-in shim address if `name` is an interposed runtime symbol
  // (__emutls_get_address, dlsym, dlopen, dlvsym, __cxa_atexit, atexit, __dso_handle,
  // readlink, readlinkat, __start_*, __stop_*, etc.).
  std::optional<void*> lookupRuntimeShim(std::string_view name) const;

  // Registers contiguous start/stop bounds for a synthesized custom ELF section.
  void registerCustomSectionBounds(std::string_view section_name,
                                   void* start_addr,
                                   void* stop_addr);

  // EmulatedTLS entry point callable by both Tier 1 JIT code and Tier 0 interpreter.
  static void* emutlsGetAddress(void* control);

  // Native ELF TLS (__tls_get_addr replacement) sharing the same per-thread table as EmulatedTLS.
  static void* nativeTlsGetAddr(void* tls_info);
  static uint64_t registerNativeTlsDescriptor(void* template_addr,
                                              size_t size,
                                              size_t align,
                                              bool is_zero_fill);
  static void* registerSharedNativeTlsSymbol(std::string_view sym_name,
                                             void* template_addr,
                                             size_t size,
                                             size_t align,
                                             bool is_zero_fill);
  static void* lookupSharedNativeTlsEmuControl(std::string_view sym_name);

  // Runs all guest-registered __cxa_atexit / atexit handlers in LIFO order before JIT teardown.
  void runExitHandlers();

  // Global active instance accessor for C-ABI trampolines (single VM per process).
  static RuntimeShims* activeInstance();

  const std::vector<std::string>& guestArgv() const { return cfg_.guest_argv; }

 private:
  void registerAtExitInternal(void (*fn)(void*), void* arg, void* dso);
  void* resolveGuestSymbolInternal(std::string_view symbol) const;
  const VMConfig& configInternal() const { return cfg_; }

  VMConfig cfg_;
  GuestLookupFn guest_lookup_;
  ExternalLibraryPool ext_libs_;
  std::string real_self_exe_;

  mutable std::mutex mu_;
  detail::TransparentStrMap<void*> builtin_shims_;
  size_t max_builtin_shim_len_ = 0;
  detail::TransparentStrMap<std::pair<void*, void*>> custom_sections_;

  struct AtExitEntry {
    void (*fn)(void*);
    void* arg;
    void* dso;
  };
  std::vector<AtExitEntry> atexit_handlers_;
  uint64_t guest_dso_handle_ = 0;
};

}  // namespace llvmvm::jit
