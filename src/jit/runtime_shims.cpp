#include "llvmvm/jit/runtime_shims.h"

#include <dlfcn.h>
#include <execinfo.h>
#include <getopt.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvmvm/jit/crash_handler.h"
#include "llvmvm/jit/symbol_registry.h"

extern "C" {
[[noreturn]] void __stack_chk_fail();
extern char __executable_start[] __attribute__((weak));
extern char __ehdr_start[] __attribute__((weak));
extern char _etext[] __attribute__((weak));
extern char _edata[] __attribute__((weak));
extern char _end[] __attribute__((weak));
}

namespace llvmvm::jit {

namespace {

// ============================================================================
// EmulatedTLS + Native ELF TLS + __cxa_thread_atexit Unified Per-Thread Table
// ============================================================================
// Matches LLVM 23's LowerEmuTLS `__emutls_v.*` control block layout:
//   struct { size_t size; size_t align; union { uintptr_t index; void* ptr; }; void* templ; }
struct EmuTlsControl {
  size_t size;
  size_t align;
  union {
    std::atomic<uintptr_t> index;
    void* ptr;
  } object;
  void* templ;
};

struct NativeTlsInfoEntry {
  uint64_t key;        // Assigned 1-based slot index in our unified TLS table
  void* template_addr; // Pointer to .tdata/.tbss symbol in JIT memory
};

struct NativeTlsDescriptor {
  uint64_t slot_index = 0;
  void* template_addr = nullptr;
  size_t size = 0;
  size_t align = 1;
  bool is_zero_fill = true;
  EmuTlsControl emutls_ctrl{};
};

struct ThreadAtExitEntry {
  void (*dtor)(void*);
  void* obj;
  void* dso;
};

struct ThreadTlsState {
  std::vector<void*> slots;
  std::vector<ThreadAtExitEntry> thread_dtors;
};

pthread_once_t g_tls_key_once = PTHREAD_ONCE_INIT;
pthread_key_t g_tls_key;
std::atomic<uintptr_t> g_next_tls_slot_index{1};
std::mutex g_tls_meta_mu;
std::unordered_map<uint64_t, std::unique_ptr<NativeTlsDescriptor>> g_native_tls_by_slot;
std::unordered_map<std::string, NativeTlsDescriptor*> g_native_tls_by_name;

void runThreadDestructors(ThreadTlsState* st) {
  if (!st) return;
  // Run thread_local destructors in strict LIFO order before freeing TLS storage,
  // looping in case a destructor registers another thread_local destructor.
  for (int pass = 0; pass < 8 && !st->thread_dtors.empty(); ++pass) {
    auto dtors = std::move(st->thread_dtors);
    st->thread_dtors.clear();
    for (auto it = dtors.rbegin(); it != dtors.rend(); ++it) {
      if (it->dtor) it->dtor(it->obj);
    }
  }
}

void tlsThreadCleanup(void* arg) {
  auto* st = static_cast<ThreadTlsState*>(arg);
  if (!st) return;
  // Keep pointer installed in pthread_key while running destructors so
  // destructors accessing other thread_local variables still find their slots!
  pthread_setspecific(g_tls_key, st);
  runThreadDestructors(st);
  pthread_setspecific(g_tls_key, nullptr);

  for (void* p : st->slots) {
    std::free(p);
  }
  delete st;
}

void initTlsKeyOnce() {
  pthread_key_create(&g_tls_key, &tlsThreadCleanup);
}

ThreadTlsState* getOrCreateThreadTlsState() {
  pthread_once(&g_tls_key_once, &initTlsKeyOnce);
  auto* st = static_cast<ThreadTlsState*>(pthread_getspecific(g_tls_key));
  if (!st) {
    st = new ThreadTlsState();
    pthread_setspecific(g_tls_key, st);
  }
  return st;
}

void* allocateTlsSlotStorage(size_t size, size_t align, const void* templ) {
  const size_t eff_align = std::max<size_t>(align, sizeof(void*));
  // Ensure eff_align is a power of two.
  size_t pow2_align = sizeof(void*);
  while (pow2_align < eff_align && pow2_align < (1ULL << 20)) {
    pow2_align <<= 1;
  }
  const size_t eff_size = std::max<size_t>(size, 1);
  void* mem = nullptr;
  if (::posix_memalign(&mem, pow2_align, eff_size) != 0 || !mem) {
    return nullptr;
  }
  if (templ && size > 0) {
    std::memcpy(mem, templ, size);
  } else {
    std::memset(mem, 0, eff_size);
  }
  return mem;
}

// ============================================================================
// C-ABI Interposed Runtime Shims
// ============================================================================
int g_vm_self_handle_sentinel = 0;
void* const kVmSelfHandle = &g_vm_self_handle_sentinel;

RuntimeShims* g_active_shims = nullptr;

// Helper to resolve real host readlink/readlinkat/execve/dl* without recursion.
extern "C" {

void* llvmvm_emutls_get_address(void* control) {
  return RuntimeShims::emutlsGetAddress(control);
}

void* llvmvm_tls_get_addr(void* tls_info) {
  return RuntimeShims::nativeTlsGetAddr(tls_info);
}

void* llvmvm_dlopen(const char* filename, int flags) {
  if (filename == nullptr) {
    return kVmSelfHandle;
  }
  std::string path(filename);

  // Try direct dlopen first if no $ORIGIN token.
  if (path.find("$ORIGIN") == std::string::npos &&
      path.find("${ORIGIN}") == std::string::npos) {
    void* h = ::dlopen(path.c_str(), flags);
    if (h) return h;
  }

  // Try origin-expanded paths relative to /proc/self/exe (or virtual_exe_path via RuntimeShims).
  std::string origin;
  char exe_buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    exe_buf[n] = '\0';
    origin = std::filesystem::path(exe_buf).parent_path().string();
  }
  auto replaceAll = [](std::string s, std::string_view from,
                       std::string_view to) {
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
      s.replace(pos, from.size(), to);
      pos += to.size();
    }
    return s;
  };
  if (!origin.empty()) {
    std::string expanded = replaceAll(path, "${ORIGIN}", origin);
    expanded = replaceAll(expanded, "$ORIGIN", origin);
    if (void* h = ::dlopen(expanded.c_str(), flags)) return h;
    if (expanded.find('/') == std::string::npos) {
      std::string in_origin = origin + "/" + expanded;
      if (void* h = ::dlopen(in_origin.c_str(), flags)) return h;
    }
  }

  return ::dlopen(filename, flags);
}

int llvmvm_dlclose(void* handle) {
  if (handle == kVmSelfHandle) return 0;
  return ::dlclose(handle);
}

void llvmvm_atexit_thunk(void* fn_ptr) {
  auto fn = reinterpret_cast<void (*)()>(fn_ptr);
  if (fn) fn();
}

int llvmvm_cxa_thread_atexit(void (*dtor)(void*), void* obj, void* dso) {
  ThreadTlsState* st = getOrCreateThreadTlsState();
  st->thread_dtors.push_back({dtor, obj, dso});
  return 0;
}

}  // extern "C"

// Known Debian/Linux SONAME fallbacks when `lib<name>.so` is an ld script or missing -dev symlink.
const char* mapKnownGlibcSoname(std::string_view short_name) {
  if (short_name == "c") return "libc.so.6";
  if (short_name == "m") return "libm.so.6";
  if (short_name == "pthread") return "libpthread.so.0";
  if (short_name == "dl") return "libdl.so.2";
  if (short_name == "rt") return "librt.so.1";
  if (short_name == "gcc_s") return "libgcc_s.so.1";
  if (short_name == "stdc++") return "libstdc++.so.6";
  if (short_name == "resolv") return "libresolv.so.2";
  if (short_name == "nsl") return "libnsl.so.2";
  if (short_name == "util") return "libutil.so.1";
  if (short_name == "crypt") return "libcrypt.so.1";
  if (short_name == "anl") return "libanl.so.1";
  if (short_name == "uuid") return "libuuid.so.1";
  if (short_name == "z") return "libz.so.1";
  if (short_name == "glib-2.0") return "libglib-2.0.so.0";
  if (short_name == "gmodule-2.0") return "libgmodule-2.0.so.0";
  if (short_name == "gobject-2.0") return "libgobject-2.0.so.0";
  if (short_name == "gthread-2.0") return "libgthread-2.0.so.0";
  if (short_name == "gio-2.0") return "libgio-2.0.so.0";
  if (short_name == "X11") return "libX11.so.6";
  if (short_name == "X11-xcb") return "libX11-xcb.so.1";
  if (short_name == "xcb") return "libxcb.so.1";
  if (short_name == "Xcomposite") return "libXcomposite.so.1";
  if (short_name == "Xdamage") return "libXdamage.so.1";
  if (short_name == "Xext") return "libXext.so.6";
  if (short_name == "Xfixes") return "libXfixes.so.3";
  if (short_name == "Xrender") return "libXrender.so.1";
  if (short_name == "Xrandr") return "libXrandr.so.2";
  if (short_name == "Xi") return "libXi.so.6";
  if (short_name == "Xtst") return "libXtst.so.6";
  if (short_name == "dbus-1") return "libdbus-1.so.3";
  if (short_name == "nss3") return "libnss3.so";
  if (short_name == "nssutil3") return "libnssutil3.so";
  if (short_name == "smime3") return "libsmime3.so";
  if (short_name == "nspr4") return "libnspr4.so";
  if (short_name == "plc4") return "libplc4.so";
  if (short_name == "plds4") return "libplds4.so";
  if (short_name == "expat") return "libexpat.so.1";
  if (short_name == "fontconfig") return "libfontconfig.so.1";
  if (short_name == "freetype") return "libfreetype.so.6";
  if (short_name == "asound") return "libasound.so.2";
  if (short_name == "cups") return "libcups.so.2";
  if (short_name == "drm") return "libdrm.so.2";
  if (short_name == "gbm") return "libgbm.so.1";
  if (short_name == "udev") return "libudev.so.1";
  if (short_name == "atk-1.0") return "libatk-1.0.so.0";
  if (short_name == "atk-bridge-2.0") return "libatk-bridge-2.0.so.0";
  if (short_name == "atspi") return "libatspi.so.0";
  if (short_name == "cairo") return "libcairo.so.2";
  if (short_name == "pango-1.0") return "libpango-1.0.so.0";
  if (short_name == "pangocairo-1.0") return "libpangocairo-1.0.so.0";
  if (short_name == "xkbcommon") return "libxkbcommon.so.0";
  return nullptr;
}

// Parse GNU ld ASCII linker scripts (like `/usr/lib/x86_64-linux-gnu/libc.so`) to extract SONAMEs.
std::vector<std::string> parseLdScriptGroupLibs(const std::string& path) {
  std::vector<std::string> libs;
  std::ifstream in(path);
  if (!in.is_open()) return libs;
  std::string content((std::istreambuf_iterator<char>(in)),
                      std::istreambuf_iterator<char>());
  if (content.find("GROUP") == std::string::npos &&
      content.find("INPUT") == std::string::npos) {
    return libs;
  }
  std::istringstream iss(content);
  std::string tok;
  while (iss >> tok) {
    // Strip punctuation like '(' ')' ','
    while (!tok.empty() && (tok.front() == '(' || tok.front() == ',')) {
      tok.erase(tok.begin());
    }
    while (!tok.empty() && (tok.back() == ')' || tok.back() == ',')) {
      tok.pop_back();
    }
    if (tok.find(".so") != std::string::npos) {
      libs.push_back(tok);
    }
  }
  return libs;
}

void splitSymver(std::string_view full,
                 std::string& sym_out,
                 std::string& ver_out) {
  size_t at = full.find('@');
  if (at == std::string_view::npos) {
    sym_out.assign(full);
    ver_out.clear();
    return;
  }
  sym_out.assign(full.substr(0, at));
  size_t vstart = at + 1;
  if (vstart < full.size() && full[vstart] == '@') ++vstart;
  ver_out.assign(full.substr(vstart));
}

void* resolveInHandle(void* h, const std::string& sym, const std::string& ver) {
  if (!h) return nullptr;
  if (!ver.empty()) {
    if (void* p = ::dlvsym(h, sym.c_str(), ver.c_str())) return p;
  }
  return ::dlsym(h, sym.c_str());
}

}  // namespace

// ============================================================================
// ExternalLibraryPool
// ============================================================================

ExternalLibraryPool::~ExternalLibraryPool() {
  std::lock_guard<std::mutex> lock(mu_);
  // Do not dlclose system_handles_ or handles_ aggressively during process teardown
  // because static destructors in loaded .so libraries may still run on exit.
  handles_.clear();
  system_handles_.clear();
}

void ExternalLibraryPool::setOriginDir(std::string origin_dir) {
  std::lock_guard<std::mutex> lock(mu_);
  origin_dir_ = std::move(origin_dir);
}

void ExternalLibraryPool::addRPath(std::string rpath) {
  std::lock_guard<std::mutex> lock(mu_);
  rpaths_.push_back(std::move(rpath));
}

std::string ExternalLibraryPool::expandOrigin(std::string_view path) const {
  std::string out(path);
  if (origin_dir_.empty()) return out;
  auto replaceAll = [&](std::string_view token) {
    size_t pos = 0;
    while ((pos = out.find(token, pos)) != std::string::npos) {
      out.replace(pos, token.size(), origin_dir_);
      pos += origin_dir_.size();
    }
  };
  replaceAll("${ORIGIN}");
  replaceAll("$ORIGIN");
  return out;
}

void ExternalLibraryPool::ensureSystemLibsLoaded() const {
  if (system_libs_loaded_) return;
  system_libs_loaded_ = true;
  // Standard Linux/glibc runtime libraries opened RTLD_LOCAL so host libLLVM-23.so
  // dependencies (libz, libzstd, libxml2) are NEVER accidentally searched!
  static constexpr const char* kSystemLibs[] = {
      "libc.so.6",
      "libm.so.6",
      "libpthread.so.0",
      "libdl.so.2",
      "librt.so.1",
      "libgcc_s.so.1",
      "ld-linux-x86-64.so.2",
      "libstdc++.so.6",
  };
  for (const char* lib : kSystemLibs) {
    void* h = ::dlopen(lib, RTLD_LAZY | RTLD_LOCAL);
    if (h) system_handles_.push_back(h);
  }
}

Error ExternalLibraryPool::loadLibrary(std::string_view lib_spec) {
  if (lib_spec.empty()) return Error::success();

  std::string spec(lib_spec);
  if (spec.starts_with("-l")) {
    spec = spec.substr(2);
  }
  if (spec.empty()) return Error::success();

  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& existing : loaded_names_) {
    if (existing == spec) return Error::success();
  }

  auto tryOpen = [&](const std::string& candidate) -> void* {
    void* h = ::dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) {
      // Fallback to RTLD_LAZY | RTLD_LOCAL for .so libraries with mutual deps.
      h = ::dlopen(candidate.c_str(), RTLD_LAZY | RTLD_LOCAL);
    }
    if (!h) {
      // Check if candidate is a GNU ld script (e.g. libc.so / libpthread.so).
      const char* err = ::dlerror();
      if (err && std::strstr(err, "invalid ELF header") != nullptr) {
        for (const auto& sub : parseLdScriptGroupLibs(candidate)) {
          if (void* sh = ::dlopen(sub.c_str(), RTLD_LAZY | RTLD_LOCAL)) {
            handles_.push_back(sh);
            return sh;
          }
        }
      }
    }
    return h;
  };

  std::vector<std::string> candidates;
  std::string expanded = expandOrigin(spec);

  if (expanded.find('/') != std::string::npos) {
    std::filesystem::path p(expanded);
    if (!p.is_absolute() && !origin_dir_.empty()) {
      candidates.push_back((std::filesystem::path(origin_dir_) / p).string());
    }
    candidates.push_back(expanded);
  } else if (expanded.find(".so") != std::string::npos) {
    for (const auto& rp : rpaths_) {
      candidates.push_back(expandOrigin(rp) + "/" + expanded);
    }
    if (!origin_dir_.empty()) {
      candidates.push_back(origin_dir_ + "/" + expanded);
    }
    candidates.push_back(expanded);
  } else {
    // Short library name (e.g. "X11", "glib-2.0", "pthread").
    if (const char* mapped = mapKnownGlibcSoname(expanded)) {
      candidates.push_back(mapped);
    }
    std::string base_so = "lib" + expanded + ".so";
    for (const auto& rp : rpaths_) {
      candidates.push_back(expandOrigin(rp) + "/" + base_so);
    }
    if (!origin_dir_.empty()) {
      candidates.push_back(origin_dir_ + "/" + base_so);
    }
    candidates.push_back(base_so);
    for (const char* ver : {"0", "1", "2", "3", "6"}) {
      candidates.push_back(base_so + "." + ver);
    }
  }

  for (const auto& cand : candidates) {
    if (void* h = tryOpen(cand)) {
      if (std::find(handles_.begin(), handles_.end(), h) == handles_.end()) {
        handles_.push_back(h);
        resolved_cache_.clear();
      }
      loaded_names_.push_back(spec);
      return Error::success();
    }
  }

  const char* last_err = ::dlerror();
  return Error::make(ErrorCode::LinkError,
                     "ExternalLibraryPool: failed to load '" + spec +
                         "': " + (last_err ? last_err : "unknown dlopen error"));
}

void* ExternalLibraryPool::resolveSymbol(std::string_view name) const {
  if (name.empty()) return nullptr;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto cit = resolved_cache_.find(name);
    if (cit != resolved_cache_.end()) return cit->second;
  }

  std::string sym;
  std::string ver;
  splitSymver(name, sym, ver);

  std::lock_guard<std::mutex> lock(mu_);
  if (auto cit = resolved_cache_.find(name); cit != resolved_cache_.end()) {
    return cit->second;
  }
  ensureSystemLibsLoaded();

  // Search explicitly declared guest external libraries first (RTLD_LOCAL),
  // then standard glibc/system runtime libraries — NEVER host RTLD_DEFAULT!
  void* found = nullptr;
  for (void* h : handles_) {
    if (void* addr = resolveInHandle(h, sym, ver)) {
      found = addr;
      break;
    }
  }
  if (!found) {
    for (void* h : system_handles_) {
      if (void* addr = resolveInHandle(h, sym, ver)) {
        found = addr;
        break;
      }
    }
  }
  resolved_cache_.emplace(std::string(name), found);
  return found;
}

void* ExternalLibraryPool::resolveNextSystemSymbol(std::string_view name) const {
  if (name.empty()) return nullptr;
  std::string sym;
  std::string ver;
  splitSymver(name, sym, ver);

  std::lock_guard<std::mutex> lock(mu_);
  ensureSystemLibsLoaded();

  // For RTLD_NEXT: search glibc/system libs first, then explicit guest external .so libs.
  for (void* h : system_handles_) {
    if (void* addr = resolveInHandle(h, sym, ver)) return addr;
  }
  for (void* h : handles_) {
    if (void* addr = resolveInHandle(h, sym, ver)) return addr;
  }
  return nullptr;
}

// ============================================================================
// RuntimeShims
// ============================================================================

void* RuntimeShims::resolveGuestSymbolInternal(std::string_view symbol) const {
  if (guest_lookup_) return guest_lookup_(symbol);
  return nullptr;
}

void RuntimeShims::registerAtExitInternal(void (*fn)(void*),
                                          void* arg,
                                          void* dso) {
  std::lock_guard<std::mutex> lock(mu_);
  atexit_handlers_.push_back({fn, arg, dso});
}

RuntimeShims::~RuntimeShims() {
  if (g_active_shims == this) g_active_shims = nullptr;
}

Error RuntimeShims::initialize(const VMConfig& cfg, GuestLookupFn guest_lookup) {
  cfg_ = cfg;
  guest_lookup_ = std::move(guest_lookup);
  g_active_shims = this;

  char exe_buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    exe_buf[n] = '\0';
    real_self_exe_.assign(exe_buf, static_cast<size_t>(n));
  }

  // Configure ExternalLibraryPool origin & rpaths.
  if (!cfg_.virtual_exe_path.empty()) {
    ext_libs_.setOriginDir(
        std::filesystem::path(cfg_.virtual_exe_path).parent_path().string());
  } else if (!cfg_.manifest_path.empty()) {
    ext_libs_.setOriginDir(
        std::filesystem::path(cfg_.manifest_path).parent_path().string());
  } else if (!real_self_exe_.empty()) {
    ext_libs_.setOriginDir(
        std::filesystem::path(real_self_exe_).parent_path().string());
  }

  for (const auto& rp : cfg_.rpaths) {
    ext_libs_.addRPath(rp);
  }
  for (const auto& lib : cfg_.external_libs) {
    // Non-fatal if an optional system lib isn't needed at runtime; log only when verbose.
    (void)ext_libs_.loadLibrary(lib);
  }

  // Register C-ABI shims.
  {
    std::lock_guard<std::mutex> lock(mu_);
    builtin_shims_.clear();
    builtin_shims_["__emutls_get_address"] =
        reinterpret_cast<void*>(&llvmvm_emutls_get_address);
    builtin_shims_["llvmvm_tls_get_addr"] =
        reinterpret_cast<void*>(&llvmvm_tls_get_addr);
    builtin_shims_["__tls_get_addr"] =
        reinterpret_cast<void*>(&llvmvm_tls_get_addr);
    builtin_shims_["__dso_handle"] = &guest_dso_handle_;
    builtin_shims_["dlclose"] = reinterpret_cast<void*>(&llvmvm_dlclose);
    builtin_shims_["__cxa_thread_atexit"] =
        reinterpret_cast<void*>(&llvmvm_cxa_thread_atexit);
    builtin_shims_["__cxa_thread_atexit_impl"] =
        reinterpret_cast<void*>(&llvmvm_cxa_thread_atexit);

    // Register real process globals that may be R_X86_64_COPY-relocated into the
    // main executable's .bss (so dlsym(libc_handle, "environ") would otherwise return
    // libc's stale shadowed copy instead of the live process environ/stdio/getopt!).
    builtin_shims_["environ"] = static_cast<void*>(&::environ);
    builtin_shims_["__environ"] = static_cast<void*>(&::environ);
    builtin_shims_["_environ"] = static_cast<void*>(&::environ);
    builtin_shims_["stdin"] = static_cast<void*>(&stdin);
    builtin_shims_["stdout"] = static_cast<void*>(&stdout);
    builtin_shims_["stderr"] = static_cast<void*>(&stderr);
    builtin_shims_["optarg"] = static_cast<void*>(&::optarg);
    builtin_shims_["optind"] = static_cast<void*>(&::optind);
    builtin_shims_["opterr"] = static_cast<void*>(&::opterr);
    builtin_shims_["optopt"] = static_cast<void*>(&::optopt);
  }

  // Wire dlopen/dlsym/dlvsym/atexit/readlink/execve C trampolines calling into this instance.
  struct ShimsTrampoline {
    static void* dlopenFn(const char* filename, int flags) {
      if (filename == nullptr) return kVmSelfHandle;
      RuntimeShims* s = RuntimeShims::activeInstance();
      std::string path(filename);
      if (path.find("$ORIGIN") == std::string::npos &&
          path.find("${ORIGIN}") == std::string::npos) {
        if (void* h = ::dlopen(path.c_str(), flags)) return h;
      }
      std::string origin;
      if (s) {
        const auto& c = s->configInternal();
        if (!c.virtual_exe_path.empty()) {
          origin = std::filesystem::path(c.virtual_exe_path).parent_path().string();
        } else if (!c.manifest_path.empty()) {
          origin = std::filesystem::path(c.manifest_path).parent_path().string();
        } else if (!s->real_self_exe_.empty()) {
          origin = std::filesystem::path(s->real_self_exe_).parent_path().string();
        }
      }
      if (!origin.empty()) {
        auto replaceAll = [](std::string str, std::string_view from,
                             std::string_view to) {
          size_t pos = 0;
          while ((pos = str.find(from, pos)) != std::string::npos) {
            str.replace(pos, from.size(), to);
            pos += to.size();
          }
          return str;
        };
        std::string expanded = replaceAll(path, "${ORIGIN}", origin);
        expanded = replaceAll(expanded, "$ORIGIN", origin);
        if (void* h = ::dlopen(expanded.c_str(), flags)) return h;
        if (expanded.find('/') == std::string::npos) {
          std::string in_origin = origin + "/" + expanded;
          if (void* h = ::dlopen(in_origin.c_str(), flags)) return h;
        }
      }
      return llvmvm_dlopen(filename, flags);
    }

    static void* dlsymFn(void* handle, const char* symbol) {
      if (!symbol) return nullptr;
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (!s) return ::dlsym(handle, symbol);
      if (handle == RTLD_NEXT) {
        if (void* p = s->externalLibs().resolveNextSystemSymbol(symbol)) return p;
        return ::dlsym(RTLD_NEXT, symbol);
      }
      if (handle == RTLD_DEFAULT || handle == kVmSelfHandle) {
        if (void* g = s->resolveGuestSymbolInternal(symbol)) return g;
        return s->externalLibs().resolveSymbol(symbol);
      }
      return ::dlsym(handle, symbol);
    }

    static int dladdrFn(const void* addr, Dl_info* info) {
      if (SymbolRegistry* reg = SymbolRegistry::active(); reg && info) {
        if (auto s = reg->lookupStable(reinterpret_cast<uintptr_t>(addr))) {
          info->dli_fname = s->module;
          info->dli_fbase = s->base;
          info->dli_sname = s->symbol;
          info->dli_saddr = s->start;
          return 1;
        }
      }
      return ::dladdr(addr, info);
    }

    static int dladdr1Fn(const void* addr, Dl_info* info, void** extra, int flags) {
      SymbolRegistry* reg = SymbolRegistry::active();
      if (reg && info && reg->lookupStable(reinterpret_cast<uintptr_t>(addr))) {
        if (extra) *extra = nullptr;  // JIT code has no ELF symbol entry or link map.
        return dladdrFn(addr, info);
      }
      return ::dladdr1(addr, info, extra, flags);
    }

    // Same format as glibc: `<file>(<symbol>+0x<offset>) [0x<address>]`. Like glibc's, the result
    // is a single malloc() block that the caller frees.
    static char** backtraceSymbolsFn(void* const* buffer, int size) {
      SymbolRegistry* reg = SymbolRegistry::active();
      char** native = ::backtrace_symbols(buffer, size);
      if (!reg || !native || size <= 0) return native;
      std::vector<std::string> lines(static_cast<size_t>(size));
      size_t bytes = lines.size() * sizeof(char*);
      bool any_jit = false;
      for (size_t i = 0; i < lines.size(); ++i) {
        const auto pc = reinterpret_cast<uintptr_t>(buffer[i]);
        // Return addresses may point just past the end of a function that never returns.
        auto s = reg->lookup(pc);
        if (!s && pc) s = reg->lookup(pc - 1);
        if (s) {
          char tail[64];
          std::snprintf(tail, sizeof(tail), "+0x%llx) [0x%llx]",
                        static_cast<unsigned long long>(pc - s->start),
                        static_cast<unsigned long long>(pc));
          lines[i] = s->module + "(" + s->symbol + tail;
          any_jit = true;
        } else {
          lines[i] = native[i];
        }
        bytes += lines[i].size() + 1;
      }
      if (!any_jit) return native;
      std::free(native);
      auto** out = static_cast<char**>(std::malloc(bytes));
      if (!out) return nullptr;
      char* text = reinterpret_cast<char*>(out + lines.size());
      for (size_t i = 0; i < lines.size(); ++i) {
        out[i] = text;
        std::memcpy(text, lines[i].c_str(), lines[i].size() + 1);
        text += lines[i].size() + 1;
      }
      return out;
    }

    // Called from crash handlers, so it must not allocate or lock.
    static void backtraceSymbolsFdFn(void* const* buffer, int size, int fd) {
      SymbolRegistry* reg = SymbolRegistry::active();
      for (int i = 0; i < size; ++i) {
        const auto pc = reinterpret_cast<uintptr_t>(buffer[i]);
        if (reg) {
          SymbolRegistry::ReadGuard guard(*reg);
          SymbolRegistry::Match m;
          if (reg->lookupAsyncSignalSafe(pc, guard, &m) ||
              (pc && reg->lookupAsyncSignalSafe(pc - 1, guard, &m))) {
            auto put = [fd](std::string_view s) {
              [[maybe_unused]] ssize_t n = ::write(fd, s.data(), s.size());
            };
            auto putHex = [&put](uint64_t v) {
              char buf[16];
              size_t p = sizeof(buf);
              do buf[--p] = "0123456789abcdef"[v & 15]; while (v >>= 4);
              put({buf + p, sizeof(buf) - p});
            };
            put(m.module);
            put("(");
            put(m.symbol);
            put("+0x");
            putHex(pc - m.start);
            put(") [0x");
            putHex(pc);
            put("]\n");
            continue;
          }
        }
        ::backtrace_symbols_fd(buffer + i, 1, fd);
      }
    }

    static void* dlvsymFn(void* handle, const char* symbol, const char* version) {
      if (!symbol) return nullptr;
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (!s) return ::dlvsym(handle, symbol, version);
      std::string combined =
          version ? (std::string(symbol) + "@" + version) : std::string(symbol);
      if (handle == RTLD_NEXT) {
        if (void* p = s->externalLibs().resolveNextSystemSymbol(combined)) {
          return p;
        }
        return ::dlvsym(RTLD_NEXT, symbol, version);
      }
      if (handle == RTLD_DEFAULT || handle == kVmSelfHandle) {
        if (void* g = s->resolveGuestSymbolInternal(symbol)) return g;
        return s->externalLibs().resolveSymbol(combined);
      }
      return ::dlvsym(handle, symbol, version);
    }

    static int cxaAtExitFn(void (*fn)(void*), void* arg, void* dso) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && fn) s->registerAtExitInternal(fn, arg, dso);
      return 0;
    }

    static int atExitFn(void (*fn)(void)) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && fn) {
        s->registerAtExitInternal(&llvmvm_atexit_thunk,
                                  reinterpret_cast<void*>(fn), nullptr);
      }
      return 0;
    }

    static void cxaFinalizeFn(void* dso) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && dso == nullptr) s->runExitHandlers();
    }

    static int pthreadAtForkFn(void (*prepare)(),
                               void (*parent)(),
                               void (*child)()) {
      return ::pthread_atfork(prepare, parent, child);
    }

    static int atQuickExitFn(void (*fn)()) {
      return ::at_quick_exit(fn);
    }

    static ssize_t readlinkFn(const char* pathname, char* buf, size_t bufsiz) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && pathname &&
          (std::strcmp(pathname, "/proc/self/exe") == 0 ||
           std::strcmp(pathname, "/proc/thread-self/exe") == 0)) {
        const auto& vexe = s->configInternal().virtual_exe_path;
        if (!vexe.empty()) {
          size_t count = std::min(bufsiz, vexe.size());
          if (buf && count > 0) std::memcpy(buf, vexe.data(), count);
          return static_cast<ssize_t>(count);
        }
      }
      return ::readlink(pathname, buf, bufsiz);
    }

    static ssize_t readlinkatFn(int dirfd,
                                const char* pathname,
                                char* buf,
                                size_t bufsiz) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && pathname &&
          (std::strcmp(pathname, "/proc/self/exe") == 0 ||
           std::strcmp(pathname, "/proc/thread-self/exe") == 0)) {
        const auto& vexe = s->configInternal().virtual_exe_path;
        if (!vexe.empty()) {
          size_t count = std::min(bufsiz, vexe.size());
          if (buf && count > 0) std::memcpy(buf, vexe.data(), count);
          return static_cast<ssize_t>(count);
        }
      }
      return ::readlinkat(dirfd, pathname, buf, bufsiz);
    }

    static int execveFn(const char* pathname,
                        char* const argv[],
                        char* const envp[]) {
      RuntimeShims* s = RuntimeShims::activeInstance();
      if (s && pathname) {
        const auto& c = s->configInternal();
        const bool is_self =
            std::strcmp(pathname, "/proc/self/exe") == 0 ||
            std::strcmp(pathname, "/proc/thread-self/exe") == 0 ||
            (!c.virtual_exe_path.empty() && pathname == c.virtual_exe_path);
        if (is_self && !c.virtual_exe_path.empty() && !c.manifest_path.empty() &&
            !s->real_self_exe_.empty() && c.virtual_exe_path != s->real_self_exe_) {
          std::vector<std::string> owned_args;
          owned_args.push_back(s->real_self_exe_);
          owned_args.push_back("run");
          owned_args.push_back("--virtual-exe");
          owned_args.push_back(c.virtual_exe_path);
          owned_args.push_back(c.manifest_path);
          owned_args.push_back("--");
          if (argv && argv[0]) {
            for (int i = 1; argv[i] != nullptr; ++i) {
              owned_args.emplace_back(argv[i]);
            }
          }
          std::vector<char*> new_argv;
          new_argv.reserve(owned_args.size() + 1);
          for (auto& a : owned_args) new_argv.push_back(a.data());
          new_argv.push_back(nullptr);
          return ::execve(s->real_self_exe_.c_str(), new_argv.data(), envp);
        }
      }
      return ::execve(pathname, argv, envp);
    }
  };

  {
    std::lock_guard<std::mutex> lock(mu_);
    builtin_shims_["dlopen"] = reinterpret_cast<void*>(&ShimsTrampoline::dlopenFn);
    builtin_shims_["dlsym"] = reinterpret_cast<void*>(&ShimsTrampoline::dlsymFn);
    builtin_shims_["dlvsym"] = reinterpret_cast<void*>(&ShimsTrampoline::dlvsymFn);
    builtin_shims_["dladdr"] = reinterpret_cast<void*>(&ShimsTrampoline::dladdrFn);
    builtin_shims_["dladdr1"] = reinterpret_cast<void*>(&ShimsTrampoline::dladdr1Fn);
    builtin_shims_["backtrace_symbols"] =
        reinterpret_cast<void*>(&ShimsTrampoline::backtraceSymbolsFn);
    builtin_shims_["backtrace_symbols_fd"] =
        reinterpret_cast<void*>(&ShimsTrampoline::backtraceSymbolsFdFn);
    if (cfg_.enable_crash_symbolizer) {
      builtin_shims_["sigaction"] = reinterpret_cast<void*>(&CrashHandler::guestSigaction);
      builtin_shims_["__sigaction"] = reinterpret_cast<void*>(&CrashHandler::guestSigaction);
      builtin_shims_["signal"] = reinterpret_cast<void*>(&CrashHandler::guestSignal);
      builtin_shims_["_exit"] = reinterpret_cast<void*>(&CrashHandler::guestExit);
      for (const char* name : {"longjmp", "_longjmp", "siglongjmp", "__longjmp_chk"}) {
        builtin_shims_[name] = reinterpret_cast<void*>(&CrashHandler::guestLongjmp);
      }
      builtin_shims_["_Exit"] = reinterpret_cast<void*>(&CrashHandler::guestExit);
      builtin_shims_["bsd_signal"] = reinterpret_cast<void*>(&CrashHandler::guestSignal);
    }
    builtin_shims_["__cxa_atexit"] =
        reinterpret_cast<void*>(&ShimsTrampoline::cxaAtExitFn);
    builtin_shims_["atexit"] = reinterpret_cast<void*>(&ShimsTrampoline::atExitFn);
    builtin_shims_["__cxa_finalize"] =
        reinterpret_cast<void*>(&ShimsTrampoline::cxaFinalizeFn);
    // Static libc_nonshared.a symbols not dynamically exported by libc.so.6:
    builtin_shims_["pthread_atfork"] =
        reinterpret_cast<void*>(&ShimsTrampoline::pthreadAtForkFn);
    builtin_shims_["__pthread_atfork"] =
        reinterpret_cast<void*>(&ShimsTrampoline::pthreadAtForkFn);
    builtin_shims_["at_quick_exit"] =
        reinterpret_cast<void*>(&ShimsTrampoline::atQuickExitFn);
    builtin_shims_["__stack_chk_fail_local"] =
        reinterpret_cast<void*>(&::__stack_chk_fail);

    // Standard Linux ELF linker-synthesized boundary symbols (used by Chrome base/debug/elf_reader.cc, etc.):
    if (__executable_start) {
      builtin_shims_["__executable_start"] = static_cast<void*>(__executable_start);
    }
    if (__ehdr_start) {
      builtin_shims_["__ehdr_start"] = static_cast<void*>(__ehdr_start);
    } else if (__executable_start) {
      builtin_shims_["__ehdr_start"] = static_cast<void*>(__executable_start);
    }
    if (_etext) {
      builtin_shims_["_etext"] = static_cast<void*>(_etext);
      builtin_shims_["etext"] = static_cast<void*>(_etext);
    }
    if (_edata) {
      builtin_shims_["_edata"] = static_cast<void*>(_edata);
      builtin_shims_["edata"] = static_cast<void*>(_edata);
    }
    if (_end) {
      builtin_shims_["_end"] = static_cast<void*>(_end);
      builtin_shims_["end"] = static_cast<void*>(_end);
    }
    if (!cfg_.virtual_exe_path.empty()) {
      builtin_shims_["readlink"] =
          reinterpret_cast<void*>(&ShimsTrampoline::readlinkFn);
      builtin_shims_["readlinkat"] =
          reinterpret_cast<void*>(&ShimsTrampoline::readlinkatFn);
      builtin_shims_["execve"] =
          reinterpret_cast<void*>(&ShimsTrampoline::execveFn);
    }
    max_builtin_shim_len_ = 0;
    for (const auto& [k, _] : builtin_shims_) {
      if (k.size() > max_builtin_shim_len_) max_builtin_shim_len_ = k.size();
    }
  }

  return Error::success();
}

std::optional<void*> RuntimeShims::lookupRuntimeShim(std::string_view name) const {
  // builtin_shims_ is immutable after initialize(); skip lock & hash entirely for long
  // mangled C++ names that exceed the longest built-in shim identifier.
  if (name.size() <= max_builtin_shim_len_) {
    auto it = builtin_shims_.find(name);
    if (it != builtin_shims_.end()) return it->second;
  }

  if (name.starts_with("__start_")) {
    std::lock_guard<std::mutex> lock(mu_);
    auto sit = custom_sections_.find(name.substr(8));
    if (sit != custom_sections_.end()) return sit->second.first;
  } else if (name.starts_with("__stop_")) {
    std::lock_guard<std::mutex> lock(mu_);
    auto sit = custom_sections_.find(name.substr(7));
    if (sit != custom_sections_.end()) return sit->second.second;
  }
  return std::nullopt;
}

void RuntimeShims::registerCustomSectionBounds(std::string_view section_name,
                                               void* start_addr,
                                               void* stop_addr) {
  std::lock_guard<std::mutex> lock(mu_);
  custom_sections_[std::string(section_name)] = {start_addr, stop_addr};
}

void* RuntimeShims::emutlsGetAddress(void* control) {
  auto* ctrl = static_cast<EmuTlsControl*>(control);
  if (!ctrl) return nullptr;

  uintptr_t idx = ctrl->object.index.load(std::memory_order_acquire);
  if (idx == 0) {
    std::lock_guard<std::mutex> lock(g_tls_meta_mu);
    idx = ctrl->object.index.load(std::memory_order_relaxed);
    if (idx == 0) {
      idx = g_next_tls_slot_index.fetch_add(1, std::memory_order_relaxed);
      ctrl->object.index.store(idx, std::memory_order_release);
    }
  }

  ThreadTlsState* st = getOrCreateThreadTlsState();
  if (idx >= st->slots.size()) {
    st->slots.resize(idx + 1, nullptr);
  }
  if (!st->slots[idx]) {
    st->slots[idx] = allocateTlsSlotStorage(ctrl->size, ctrl->align, ctrl->templ);
  }
  return st->slots[idx];
}

uint64_t RuntimeShims::registerNativeTlsDescriptor(void* template_addr,
                                                   size_t size,
                                                   size_t align,
                                                   bool is_zero_fill) {
  std::lock_guard<std::mutex> lock(g_tls_meta_mu);
  uint64_t slot = g_next_tls_slot_index.fetch_add(1, std::memory_order_relaxed);
  auto desc = std::make_unique<NativeTlsDescriptor>();
  desc->slot_index = slot;
  desc->template_addr = template_addr;
  desc->size = std::max<size_t>(size, 1);
  desc->align = std::max<size_t>(align, 1);
  desc->is_zero_fill = is_zero_fill;
  desc->emutls_ctrl.size = desc->size;
  desc->emutls_ctrl.align = desc->align;
  desc->emutls_ctrl.object.index.store(slot, std::memory_order_relaxed);
  desc->emutls_ctrl.templ = is_zero_fill ? nullptr : template_addr;
  g_native_tls_by_slot[slot] = std::move(desc);
  return slot;
}

void* RuntimeShims::registerSharedNativeTlsSymbol(std::string_view sym_name,
                                                  void* template_addr,
                                                  size_t size,
                                                  size_t align,
                                                  bool is_zero_fill) {
  std::lock_guard<std::mutex> lock(g_tls_meta_mu);
  std::string key(sym_name);
  auto it = g_native_tls_by_name.find(key);
  if (it != g_native_tls_by_name.end()) {
    return &it->second->emutls_ctrl;
  }
  uint64_t slot = g_next_tls_slot_index.fetch_add(1, std::memory_order_relaxed);
  auto desc = std::make_unique<NativeTlsDescriptor>();
  desc->slot_index = slot;
  desc->template_addr = template_addr;
  desc->size = std::max<size_t>(size, 1);
  desc->align = std::max<size_t>(align, 1);
  desc->is_zero_fill = is_zero_fill;
  desc->emutls_ctrl.size = desc->size;
  desc->emutls_ctrl.align = desc->align;
  desc->emutls_ctrl.object.index.store(slot, std::memory_order_relaxed);
  desc->emutls_ctrl.templ = is_zero_fill ? nullptr : template_addr;
  NativeTlsDescriptor* raw = desc.get();
  g_native_tls_by_slot[slot] = std::move(desc);
  g_native_tls_by_name[std::move(key)] = raw;
  return &raw->emutls_ctrl;
}

void* RuntimeShims::lookupSharedNativeTlsEmuControl(std::string_view sym_name) {
  std::lock_guard<std::mutex> lock(g_tls_meta_mu);
  auto it = g_native_tls_by_name.find(std::string(sym_name));
  if (it != g_native_tls_by_name.end()) {
    return &it->second->emutls_ctrl;
  }
  return nullptr;
}

void* RuntimeShims::nativeTlsGetAddr(void* tls_info) {
  auto* info = static_cast<NativeTlsInfoEntry*>(tls_info);
  if (!info || info->key == 0) return nullptr;

  size_t size = 8;
  size_t align = 8;
  const void* templ = nullptr;
  {
    std::lock_guard<std::mutex> lock(g_tls_meta_mu);
    auto it = g_native_tls_by_slot.find(info->key);
    if (it == g_native_tls_by_slot.end()) return nullptr;
    size = it->second->size;
    align = it->second->align;
    templ = it->second->is_zero_fill ? nullptr : it->second->template_addr;
  }

  ThreadTlsState* st = getOrCreateThreadTlsState();
  const size_t idx = static_cast<size_t>(info->key);
  if (idx >= st->slots.size()) {
    st->slots.resize(idx + 1, nullptr);
  }
  if (!st->slots[idx]) {
    st->slots[idx] = allocateTlsSlotStorage(size, align, templ);
  }
  return st->slots[idx];
}

void RuntimeShims::runExitHandlers() {
  // First run main thread's thread_local destructors if any were registered.
  pthread_once(&g_tls_key_once, &initTlsKeyOnce);
  if (auto* st = static_cast<ThreadTlsState*>(pthread_getspecific(g_tls_key))) {
    runThreadDestructors(st);
  }

  // Then run guest __cxa_atexit / atexit handlers in strict LIFO order.
  for (int pass = 0; pass < 8; ++pass) {
    std::vector<AtExitEntry> batch;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (atexit_handlers_.empty()) break;
      batch = std::move(atexit_handlers_);
      atexit_handlers_.clear();
    }
    for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
      if (it->fn) it->fn(it->arg);
    }
  }
}

RuntimeShims* RuntimeShims::activeInstance() { return g_active_shims; }

}  // namespace llvmvm::jit
