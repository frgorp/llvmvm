#include "llvmvm/jit/demand_compiler.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include <fcntl.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <llvm/BinaryFormat/Magic.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/StringTableBuilder.h>
#include <llvm/Object/ELFObjectFile.h>
#include <llvm/Object/IRSymtab.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Allocator.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/TargetParser/Triple.h>

#include "llvmvm/core/util.h"
#include "llvmvm/hotswap/json_util.h"

extern char** environ;

namespace llvmvm::jit {

namespace {

namespace fs = std::filesystem;

constexpr const char* kDirtyTsvFilename = ".llvmvm_dirty_objs.tsv";
constexpr size_t kDefaultMaxUnresolvedCandidates = 8;
constexpr int kDemandRpcTimeoutMs = 120000;

int64_t nowMonotonicNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

int64_t nowRealtimeNs() {
  struct timespec ts {};
  ::clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

struct FileStatInfo {
  bool exists = false;
  int64_t mtime_ns = 0;
  int64_t size = 0;
  ino_t ino = 0;
};

FileStatInfo statRegularFile(const std::string& path) {
  FileStatInfo info;
  if (path.empty()) return info;
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return info;
  info.exists = true;
  info.mtime_ns =
      static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL + static_cast<int64_t>(st.st_mtim.tv_nsec);
  info.size = static_cast<int64_t>(st.st_size);
  info.ino = st.st_ino;
  return info;
}

std::string toAbsNormalized(const std::string& path) {
  if (path.empty()) return {};
  std::error_code ec;
  fs::path p = fs::absolute(fs::path(path), ec);
  if (ec) return fs::path(path).lexically_normal().string();
  return p.lexically_normal().string();
}

bool isSafeRelativePath(std::string_view p) {
  if (p.empty() || p.front() == '/' || p.find('\0') != std::string_view::npos) {
    return false;
  }
  fs::path fp(p);
  for (const auto& comp : fp) {
    if (comp == "..") return false;
  }
  std::string norm = fp.lexically_normal().string();
  if (norm.empty() || norm == "." || norm.front() == '/' || norm.starts_with("..")) {
    return false;
  }
  return true;
}

std::string normalizeRelPath(std::string_view p) {
  std::string norm = util::normalizePath(p);
  while (norm.starts_with("./")) norm.erase(0, 2);
  return norm;
}

std::string normalizeAlphaNum(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s) {
    if (std::isalnum(c)) {
      out.push_back(static_cast<char>(std::tolower(c)));
    }
  }
  return out;
}

std::string fnv1a64Hex(std::string_view s) {
  uint64_t h = 14695981039346656037ULL;
  for (unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  char buf[20];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return std::string(buf);
}

bool isDemandCompileQuiet() {
  const char* q = std::getenv("LLVMVM_DEMAND_COMPILE_QUIET");
  return q && *q && std::string_view(q) != "0";
}

std::string resolveDemandOptLevel() {
  const char* env = std::getenv("LLVMVM_DEMAND_COMPILE_OPT");
  if (env && *env) {
    std::string_view v(env);
    if (v == "0" || v == "1" || v == "2" || v == "3") return std::string(v);
  }
  return "0";
}

int64_t statThrottleNs() {
  static const int64_t kThrottleNs = []() -> int64_t {
    const char* env = std::getenv("LLVMVM_DEMAND_STAT_MS");
    if (env && *env) {
      char* end = nullptr;
      long long ms = std::strtoll(env, &end, 10);
      if (end && *end == '\0' && ms >= 0 && ms <= 60000) {
        return static_cast<int64_t>(ms) * 1000000LL;
      }
    }
    return 50LL * 1000000LL;  // 50 ms default
  }();
  return kThrottleNs;
}

size_t maxUnresolvedCandidates() {
  const char* env = std::getenv("LLVMVM_DEMAND_MAX_CANDIDATES");
  if (env && *env) {
    char* end = nullptr;
    unsigned long v = std::strtoul(env, &end, 10);
    if (end && *end == '\0' && v > 0 && v <= 128) return static_cast<size_t>(v);
  }
  return kDefaultMaxUnresolvedCandidates;
}

std::string findCtlBinary(const std::string& override_path, const std::string& out_dir) {
  if (!override_path.empty()) return override_path;
  if (const char* env = std::getenv("LLVMVM_CTL_BIN"); env && *env) {
    return std::string(env);
  }
  char exe_buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
  if (n > 0) {
    exe_buf[n] = '\0';
    fs::path sibling = fs::path(exe_buf).parent_path() / "llvmvm-ctl";
    if (::access(sibling.c_str(), X_OK) == 0) {
      return sibling.string();
    }
  }
  if (!out_dir.empty()) {
    fs::path in_out = fs::path(out_dir) / "llvmvm-ctl";
    if (::access(in_out.c_str(), X_OK) == 0) {
      return in_out.string();
    }
  }
  return "llvmvm-ctl";
}

// Ensures freshly produced files satisfy mtime_ns >= min_mtime_ns despite coarse kernel clocks.
void bumpFileMtimeFloor(const std::string& path, int64_t min_mtime_ns) {
  if (min_mtime_ns <= 0) return;
  FileStatInfo st = statRegularFile(path);
  if (!st.exists || st.mtime_ns >= min_mtime_ns) return;
  const int64_t target_ns = std::max(nowRealtimeNs(), min_mtime_ns);
  struct timespec times[2];
  times[0].tv_sec = 0;
  times[0].tv_nsec = UTIME_OMIT;
  times[1].tv_sec = static_cast<time_t>(target_ns / 1000000000LL);
  times[1].tv_nsec = static_cast<long>(target_ns % 1000000000LL);
  (void)::utimensat(AT_FDCWD, path.c_str(), times, 0);
}

class ScopedFlock {
 public:
  ScopedFlock() = default;
  ~ScopedFlock() { release(); }

  ScopedFlock(const ScopedFlock&) = delete;
  ScopedFlock& operator=(const ScopedFlock&) = delete;

  Error acquire(const std::string& lock_root, std::string_view rel_obj_path) {
    fs::path lock_dir = fs::path(lock_root) / ".locks";
    std::error_code ec;
    fs::create_directories(lock_dir, ec);
    if (ec) {
      return Error::make(ErrorCode::IOError,
                         "failed to create demand-compile lock dir '" + lock_dir.string() +
                             "': " + ec.message());
    }

    fs::path lock_path = lock_dir / (fnv1a64Hex(rel_obj_path) + ".lock");
    fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (fd_ < 0) {
      int err = errno;
      return Error::make(ErrorCode::IOError,
                         "failed to open demand-compile lock '" + lock_path.string() +
                             "': " + std::strerror(err));
    }

    while (::flock(fd_, LOCK_EX) != 0) {
      if (errno == EINTR) continue;
      int err = errno;
      ::close(fd_);
      fd_ = -1;
      return Error::make(ErrorCode::IOError,
                         "flock failed on '" + lock_path.string() + "': " + std::strerror(err));
    }
    return Error::success();
  }

  void release() {
    if (fd_ >= 0) {
      (void)::flock(fd_, LOCK_UN);
      ::close(fd_);
      fd_ = -1;
    }
  }

 private:
  int fd_ = -1;
};

struct SpawnResult {
  int exit_code = -1;
  int spawn_errno = 0;
  std::string output;
};

SpawnResult runSubprocessCapture(const std::vector<std::string>& args) {
  SpawnResult res;
  if (args.empty()) {
    res.spawn_errno = EINVAL;
    return res;
  }

  int pipefd[2] = {-1, -1};
  if (::pipe2(pipefd, O_CLOEXEC) != 0) {
    res.spawn_errno = errno;
    return res;
  }

  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addclose(&actions, pipefd[0]);
  posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, pipefd[1], STDERR_FILENO);
  posix_spawn_file_actions_addclose(&actions, pipefd[1]);

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (const auto& s : args) argv.push_back(const_cast<char*>(s.c_str()));
  argv.push_back(nullptr);

  pid_t pid = -1;
  int rc = ::posix_spawnp(&pid, args[0].c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  ::close(pipefd[1]);

  if (rc != 0) {
    ::close(pipefd[0]);
    res.spawn_errno = rc;
    return res;
  }

  char buf[4096];
  while (true) {
    ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
    if (n > 0) {
      res.output.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      break;
    }
  }
  ::close(pipefd[0]);

  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno == EINTR) continue;
    res.exit_code = -1;
    return res;
  }
  if (WIFEXITED(status)) {
    res.exit_code = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.exit_code = 128 + WTERMSIG(status);
  }
  return res;
}

std::string stripQuerySymbolDecorations(std::string_view sym) {
  if (sym.starts_with("__emutls_v.") || sym.starts_with("__emutls_t.")) {
    sym.remove_prefix(11);
  }
  size_t ver_pos = sym.find("$llvmvm_v");
  if (ver_pos != std::string_view::npos) {
    sym = sym.substr(0, ver_pos);
  }
  return std::string(sym);
}

// Extracts normalized lowercase alphanumeric tokens from a demangled symbol name,
// prioritizing qualified scopes and function/class stems (excluding parameter lists).
std::vector<std::string> extractSymbolTokens(std::string_view mangled) {
  std::vector<std::string> tokens;
  std::unordered_set<std::string> seen;
  auto addToken = [&](std::string_view raw) {
    std::string norm = normalizeAlphaNum(raw);
    if (norm.size() < 3) return;
    if (norm == "std" || norm == "base" || norm == "internal" || norm == "detail" ||
        norm == "anon" || norm == "anonymous" || norm == "namespace" || norm == "const" ||
        norm == "void" || norm == "char" || norm == "unsigned" || norm == "signed" ||
        norm == "long" || norm == "short" || norm == "struct" || norm == "class") {
      return;
    }
    if (seen.insert(norm).second) tokens.push_back(std::move(norm));
  };

  std::string demangled = demangleSymbol(mangled);
  // Trim parameter list outside template angle brackets so param types don't dilute stem ranking.
  std::string head = demangled;
  int angle_depth = 0;
  for (size_t i = 0; i < demangled.size(); ++i) {
    if (demangled[i] == '<') ++angle_depth;
    else if (demangled[i] == '>' && angle_depth > 0) --angle_depth;
    else if (demangled[i] == '(' && angle_depth == 0) {
      head = demangled.substr(0, i);
      break;
    }
  }

  // Extract identifier chunks [A-Za-z_][A-Za-z0-9_]* from demangled head.
  size_t i = 0;
  while (i < head.size()) {
    unsigned char c = static_cast<unsigned char>(head[i]);
    if (std::isalpha(c) || c == '_') {
      size_t start = i++;
      while (i < head.size()) {
        unsigned char c2 = static_cast<unsigned char>(head[i]);
        if (std::isalnum(c2) || c2 == '_') ++i;
        else break;
      }
      addToken(std::string_view(head).substr(start, i - start));
    } else {
      ++i;
    }
  }

  // Fallback for plain C symbols or non-Itanium names.
  if (tokens.empty()) {
    addToken(mangled);
  }
  return tokens;
}

void collectBitcodeDefinedSymbols(llvm::MemoryBufferRef bc_buf,
                                  std::vector<std::string>& out_syms) {
  auto bfc_or_err = llvm::getBitcodeFileContents(bc_buf);
  if (!bfc_or_err) {
    llvm::consumeError(bfc_or_err.takeError());
    return;
  }
  llvm::BitcodeFileContents& bfc = *bfc_or_err;
  if (bfc.Mods.empty()) return;

  llvm::irsymtab::FileContents owned_fc;
  llvm::irsymtab::Reader reader;
  bool used_fast_path = false;

  if (!bfc.StrtabForSymtab.empty() &&
      bfc.Symtab.size() >= sizeof(llvm::irsymtab::storage::Header)) {
    const auto* hdr =
        reinterpret_cast<const llvm::irsymtab::storage::Header*>(bfc.Symtab.data());
    if (hdr->Version == llvm::irsymtab::storage::Header::kCurrentVersion) {
      llvm::irsymtab::Reader direct_reader(bfc.Symtab, bfc.StrtabForSymtab);
      if (direct_reader.getNumModules() == bfc.Mods.size()) {
        reader = direct_reader;
        used_fast_path = true;
      }
    }
  }

  if (!used_fast_path) {
    auto fc_or_err = llvm::irsymtab::readBitcode(bfc);
    if (fc_or_err) {
      owned_fc = std::move(*fc_or_err);
      reader = owned_fc.TheReader;
    } else {
      llvm::consumeError(fc_or_err.takeError());
      llvm::LLVMContext ctx;
      std::vector<std::unique_ptr<llvm::Module>> owned_mods;
      std::vector<llvm::Module*> mod_ptrs;
      for (auto& bm : bfc.Mods) {
        auto m_or_err = bm.getLazyModule(ctx, /*ShouldLazyLoadMetadata=*/true,
                                         /*IsImporting=*/false);
        if (!m_or_err) {
          llvm::consumeError(m_or_err.takeError());
          return;
        }
        if ((*m_or_err)->getTargetTriple().empty()) {
          (*m_or_err)->setTargetTriple(llvm::Triple("x86_64-unknown-linux-gnu"));
        }
        if ((*m_or_err)->getDataLayoutStr().empty()) {
          (*m_or_err)->setDataLayout(
              "e-m:e-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128");
        }
        mod_ptrs.push_back(m_or_err->get());
        owned_mods.push_back(std::move(*m_or_err));
      }
      llvm::StringTableBuilder stb(llvm::StringTableBuilder::RAW);
      llvm::BumpPtrAllocator alloc;
      if (auto err = llvm::irsymtab::build(mod_ptrs, owned_fc.Symtab, stb, alloc)) {
        llvm::consumeError(std::move(err));
        return;
      }
      stb.finalizeInOrder();
      owned_fc.Strtab.resize(stb.getSize());
      stb.write(reinterpret_cast<uint8_t*>(owned_fc.Strtab.data()));
      owned_fc.TheReader = {
          llvm::StringRef(owned_fc.Symtab.data(), owned_fc.Symtab.size()),
          llvm::StringRef(owned_fc.Strtab.data(), owned_fc.Strtab.size())};
      reader = owned_fc.TheReader;
    }
  }

  const size_t num_mods = reader.getNumModules();
  for (size_t m = 0; m < num_mods; ++m) {
    for (const llvm::irsymtab::Symbol& sym : reader.module_symbols(static_cast<unsigned>(m))) {
      if (sym.isUndefined()) continue;
      llvm::StringRef name_ref = sym.getName();
      if (!name_ref.empty()) {
        out_syms.emplace_back(name_ref.data(), name_ref.size());
      }
    }
  }
}

void collectObjectDefinedSymbols(const std::string& obj_path,
                                 std::vector<std::string>& out_syms) {
  auto buf_or_ec = llvm::MemoryBuffer::getFile(obj_path);
  if (!buf_or_ec) return;
  llvm::MemoryBufferRef buf = (*buf_or_ec)->getMemBufferRef();

  llvm::file_magic magic = llvm::identify_magic(buf.getBuffer());
  if (magic == llvm::file_magic::bitcode) {
    collectBitcodeDefinedSymbols(buf, out_syms);
    return;
  }

  if (magic == llvm::file_magic::elf_relocatable) {
    auto obj_or_err = llvm::object::ObjectFile::createELFObjectFile(buf);
    if (!obj_or_err) {
      llvm::consumeError(obj_or_err.takeError());
      return;
    }
    llvm::object::ObjectFile& obj = **obj_or_err;

    // Check embedded bitcode sections (.llvmbc / .llvm.lto) first.
    for (const auto& sec : obj.sections()) {
      auto name_or_err = sec.getName();
      if (!name_or_err) {
        llvm::consumeError(name_or_err.takeError());
        continue;
      }
      if (*name_or_err == ".llvmbc" || *name_or_err == ".llvm.lto") {
        auto data_or_err = sec.getContents();
        if (!data_or_err) {
          llvm::consumeError(data_or_err.takeError());
          continue;
        }
        collectBitcodeDefinedSymbols(
            llvm::MemoryBufferRef(*data_or_err, obj_path), out_syms);
      }
    }

    // Also collect defined ELF symbols (handles native ELF .o and module asm).
    for (const auto& sym : obj.symbols()) {
      auto flags_or_err = sym.getFlags();
      if (!flags_or_err) {
        llvm::consumeError(flags_or_err.takeError());
        continue;
      }
      uint32_t flags = *flags_or_err;
      if ((flags & llvm::object::BasicSymbolRef::SF_Undefined) != 0) continue;
      if ((flags & llvm::object::BasicSymbolRef::SF_Global) == 0) continue;
      auto name_or_err = sym.getName();
      if (!name_or_err) {
        llvm::consumeError(name_or_err.takeError());
        continue;
      }
      if (!name_or_err->empty()) {
        out_syms.emplace_back(name_or_err->data(), name_or_err->size());
      }
    }
  }
}

std::string extractJsonProducedOutput(std::string_view stdout_text) {
  size_t first_brace = stdout_text.find('{');
  size_t last_brace = stdout_text.rfind('}');
  if (first_brace == std::string_view::npos || last_brace == std::string_view::npos ||
      last_brace < first_brace) {
    return {};
  }
  auto parsed = hotswap::json::parse(
      stdout_text.substr(first_brace, last_brace - first_brace + 1));
  if (!parsed.ok() || !parsed.value().isObject()) return {};
  const auto* files = parsed.value().get("files");
  if (!files || !files->isArray() || files->asArray().empty()) return {};
  const auto& first = files->asArray().front();
  if (!first.isObject()) return {};
  for (const char* key : {"output_path", "bitcode_path", "output"}) {
    if (const auto* v = first.get(key); v && v->isString() && !v->asString().empty()) {
      return v->asString();
    }
  }
  return {};
}

}  // namespace

// ===========================================================================
// DemandCompiler
// ===========================================================================

DemandCompiler::DemandCompiler(const index::ManifestReader* manifest,
                               std::string base_dir,
                               std::string overlay_dir,
                               std::string ctl_binary_override)
    : manifest_(manifest),
      abs_base_dir_(toAbsNormalized(base_dir)),
      abs_overlay_dir_(toAbsNormalized(overlay_dir)),
      ctl_binary_override_(std::move(ctl_binary_override)) {
  refreshDirtyList();
}

DemandCompiler::~DemandCompiler() = default;

void DemandCompiler::setSelfControlSocket(std::string socket_path) {
  std::lock_guard<std::mutex> lock(self_sock_mu_);
  self_control_socket_ = std::move(socket_path);
  self_control_owner_pid_ = static_cast<int32_t>(::getpid());
}

void DemandCompiler::setManifest(const index::ManifestReader* manifest) {
  {
    std::lock_guard<std::mutex> rlock(resolve_mu_);
    manifest_ = manifest;
    rel_index_built_ = false;
    rel_obj_to_modules_.clear();
    extra_sym_to_rel_obj_.clear();
    scanned_obj_mtime_ns_.clear();
  }
  refreshDirtyList();
}

bool DemandCompiler::isSelfControlSocket(std::string_view sock) const {
  if (sock.empty()) return false;
  std::lock_guard<std::mutex> lock(self_sock_mu_);
  return !self_control_socket_.empty() &&
         self_control_owner_pid_ == static_cast<int32_t>(::getpid()) &&
         sock == self_control_socket_;
}

void DemandCompiler::maybeRefreshDirtyList() const {
  const int64_t now = nowMonotonicNs();
  const int64_t prev = last_stat_mono_ns_.load(std::memory_order_relaxed);
  if (prev != 0 && (now - prev) < statThrottleNs()) {
    return;
  }
  refreshDirtyList();
}

void DemandCompiler::refreshDirtyList() const {
  const int64_t now = nowMonotonicNs();
  std::string ov_tsv =
      abs_overlay_dir_.empty() ? std::string() : (fs::path(abs_overlay_dir_) / kDirtyTsvFilename).string();
  std::string base_tsv =
      abs_base_dir_.empty() ? std::string() : (fs::path(abs_base_dir_) / kDirtyTsvFilename).string();

  FileStatInfo ov_st = statRegularFile(ov_tsv);
  FileStatInfo base_st = (base_tsv == ov_tsv) ? FileStatInfo{} : statRegularFile(base_tsv);

  std::string chosen_path;
  FileStatInfo chosen_st;
  if (ov_st.exists && base_st.exists) {
    if (base_st.mtime_ns > ov_st.mtime_ns) {
      chosen_path = base_tsv;
      chosen_st = base_st;
    } else {
      chosen_path = ov_tsv;
      chosen_st = ov_st;
    }
  } else if (ov_st.exists) {
    chosen_path = ov_tsv;
    chosen_st = ov_st;
  } else if (base_st.exists) {
    chosen_path = base_tsv;
    chosen_st = base_st;
  }

  if (!chosen_st.exists) {
    {
      std::shared_lock<std::shared_mutex> slock(dirty_mu_);
      if (dirty_by_rel_obj_.empty() && active_tsv_path_.empty()) {
        last_stat_mono_ns_.store(now, std::memory_order_relaxed);
        return;
      }
    }
    std::unique_lock<std::shared_mutex> ulock(dirty_mu_);
    dirty_by_rel_obj_.clear();
    active_tsv_path_.clear();
    active_tsv_mtime_ns_ = -1;
    active_tsv_size_ = -1;
    dirty_count_.store(0, std::memory_order_release);
    last_stat_mono_ns_.store(now, std::memory_order_relaxed);
    return;
  }

  {
    std::shared_lock<std::shared_mutex> slock(dirty_mu_);
    if (chosen_path == active_tsv_path_ &&
        chosen_st.mtime_ns == active_tsv_mtime_ns_ &&
        chosen_st.size == active_tsv_size_) {
      last_stat_mono_ns_.store(now, std::memory_order_relaxed);
      return;
    }
  }

  std::ifstream in(chosen_path);
  if (!in) {
    last_stat_mono_ns_.store(now, std::memory_order_relaxed);
    return;
  }

  std::unordered_map<std::string, DirtyObjEntry> parsed;
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::string_view sv = util::trim(line);
    if (sv.empty() || sv.front() == '#') continue;

    // Schema: <rel_obj>\t<source>\t<out_dir_abs>\t<dirty_since_ns>
    size_t t1 = sv.find('\t');
    if (t1 == std::string_view::npos) continue;
    size_t t2 = sv.find('\t', t1 + 1);
    if (t2 == std::string_view::npos) continue;
    size_t t3 = sv.find('\t', t2 + 1);
    if (t3 == std::string_view::npos) continue;

    std::string_view rel_raw = sv.substr(0, t1);
    std::string_view src_raw = sv.substr(t1 + 1, t2 - (t1 + 1));
    std::string_view out_raw = sv.substr(t2 + 1, t3 - (t2 + 1));
    std::string_view ns_raw = sv.substr(t3 + 1);
    if (size_t extra_tab = ns_raw.find('\t'); extra_tab != std::string_view::npos) {
      ns_raw = ns_raw.substr(0, extra_tab);
    }

    if (!isSafeRelativePath(rel_raw)) continue;
    std::string rel = normalizeRelPath(rel_raw);

    DirtyObjEntry entry;
    entry.rel_obj_path = rel;
    entry.source_file = std::string(src_raw);
    entry.out_dir_abs = out_raw.empty() ? abs_base_dir_ : toAbsNormalized(std::string(out_raw));
    char* end = nullptr;
    std::string ns_str(ns_raw);
    entry.dirty_since_ns = std::strtoll(ns_str.c_str(), &end, 10);
    if (!end || end == ns_str.c_str()) entry.dirty_since_ns = 0;

    entry.norm_stem = normalizeAlphaNum(fs::path(rel).stem().string());
    entry.norm_path = normalizeAlphaNum(rel);
    parsed[std::move(rel)] = std::move(entry);
  }

  std::unique_lock<std::shared_mutex> ulock(dirty_mu_);
  dirty_by_rel_obj_ = std::move(parsed);
  active_tsv_path_ = std::move(chosen_path);
  active_tsv_mtime_ns_ = chosen_st.mtime_ns;
  active_tsv_size_ = chosen_st.size;
  dirty_count_.store(dirty_by_rel_obj_.size(), std::memory_order_release);
  last_stat_mono_ns_.store(now, std::memory_order_relaxed);
}

bool DemandCompiler::hasDirtyObjects() const {
  maybeRefreshDirtyList();
  return dirty_count_.load(std::memory_order_acquire) > 0;
}

std::string DemandCompiler::relativeObjectPath(const index::ModuleDescriptor& desc) const {
  fs::path p(desc.file_path);
  if (!p.is_absolute() && !abs_base_dir_.empty()) {
    p = fs::path(abs_base_dir_) / p;
  }
  if ((desc.flags & index::kModFlagIsArchiveMember) &&
      (desc.flags & index::kModFlagIsThinArchive)) {
    fs::path mp(desc.member_name);
    if (!mp.is_absolute()) {
      mp = p.parent_path() / mp;
    }
    p = mp;
  }

  std::error_code ec;
  fs::path abs_p = fs::absolute(p, ec);
  std::string abs_str = ec ? p.lexically_normal().string() : abs_p.lexically_normal().string();
  if (abs_base_dir_.empty()) {
    return normalizeRelPath(desc.file_path);
  }
  std::string rel = util::makeRelativeIfUnder(abs_base_dir_, abs_str);
  if (rel.empty() || rel == "." || rel.front() == '/' || rel.starts_with("..")) {
    return {};
  }
  return normalizeRelPath(rel);
}

bool DemandCompiler::isDirty(const index::ModuleDescriptor& desc) const {
  maybeRefreshDirtyList();
  if (dirty_count_.load(std::memory_order_acquire) == 0) return false;
  std::string rel = relativeObjectPath(desc);
  if (rel.empty()) return false;
  std::shared_lock<std::shared_mutex> slock(dirty_mu_);
  return dirty_by_rel_obj_.contains(rel);
}

std::shared_ptr<std::mutex> DemandCompiler::getObjectMutex(const std::string& key) const {
  std::lock_guard<std::mutex> lock(obj_locks_mu_);
  auto& ptr = obj_locks_[key];
  if (!ptr) ptr = std::make_shared<std::mutex>();
  return ptr;
}

Result<bool> DemandCompiler::ensureFresh(const index::ModuleDescriptor& desc) {
  maybeRefreshDirtyList();
  if (dirty_count_.load(std::memory_order_acquire) == 0) return false;

  std::string rel = relativeObjectPath(desc);
  if (rel.empty()) return false;

  DirtyObjEntry entry;
  {
    std::shared_lock<std::shared_mutex> slock(dirty_mu_);
    auto it = dirty_by_rel_obj_.find(rel);
    if (it == dirty_by_rel_obj_.end()) return false;
    entry = it->second;
  }

  auto res = ensureEntryFresh(entry, /*allow_rpc=*/true);
  if (!res.ok()) return res.error();
  return true;
}

Result<hotswap::DemandCompileSummary> DemandCompiler::ensureEntryFresh(
    const DirtyObjEntry& entry,
    bool allow_rpc) {
  const std::string effective_overlay = abs_overlay_dir_;
  const std::string out_dir = entry.out_dir_abs.empty() ? abs_base_dir_ : entry.out_dir_abs;
  if (out_dir.empty()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "demand compile missing out_dir for '" + entry.rel_obj_path + "'");
  }

  const std::string target_path =
      (!effective_overlay.empty()
           ? (fs::path(effective_overlay) / entry.rel_obj_path)
           : (fs::path(out_dir) / entry.rel_obj_path))
          .lexically_normal()
          .string();

  // Fast freshness check before taking any locks or spawning processes.
  FileStatInfo st = statRegularFile(target_path);
  if (st.exists && st.mtime_ns >= entry.dirty_since_ns) {
    stat_overlay_fresh_hits_.fetch_add(1, std::memory_order_relaxed);
    return hotswap::DemandCompileSummary{entry.rel_obj_path, target_path, /*compiled=*/false, 0.0};
  }

  std::string control_sock;
  if (allow_rpc) {
    if (const char* env_sock = std::getenv("LLVMVM_CONTROL_SOCK"); env_sock && *env_sock) {
      if (!isSelfControlSocket(env_sock)) {
        control_sock = env_sock;
      }
    }
  }

  const char* via_rpc_env = std::getenv("LLVMVM_DEMAND_COMPILE_VIA_RPC");
  const bool use_rpc = (via_rpc_env && std::string_view(via_rpc_env) == "1");

  if (use_rpc) {
    if (!allow_rpc || control_sock.empty()) {
      return Error::make(ErrorCode::InvalidArgument,
                         "LLVMVM_DEMAND_COMPILE_VIA_RPC=1 requires an external "
                         "LLVMVM_CONTROL_SOCK");
    }
    return compileEntryViaRpc(entry, effective_overlay, control_sock);
  }

  // Default: compile locally and fail closed on any access or compilation error.
  return compileEntryLocal(entry, effective_overlay);
}

Result<hotswap::DemandCompileSummary> DemandCompiler::compileEntryLocal(
    const DirtyObjEntry& entry,
    const std::string& effective_overlay) {
  const std::string out_dir = entry.out_dir_abs.empty() ? abs_base_dir_ : entry.out_dir_abs;
  if (out_dir.empty()) {
    return Error::make(ErrorCode::InvalidArgument,
                       "demand compile missing out_dir for '" + entry.rel_obj_path + "'");
  }
  const std::string target_path =
      (!effective_overlay.empty()
           ? (fs::path(effective_overlay) / entry.rel_obj_path)
           : (fs::path(out_dir) / entry.rel_obj_path))
          .lexically_normal()
          .string();

  // 1. In-process per-object mutex prevents concurrent threads from double-compiling.
  auto obj_mu = getObjectMutex(target_path);
  std::lock_guard<std::mutex> inproc_lock(*obj_mu);

  FileStatInfo st = statRegularFile(target_path);
  if (st.exists && st.mtime_ns >= entry.dirty_since_ns) {
    stat_overlay_fresh_hits_.fetch_add(1, std::memory_order_relaxed);
    return hotswap::DemandCompileSummary{entry.rel_obj_path, target_path, /*compiled=*/false, 0.0};
  }

  // 2. Cross-process per-object flock coordinates parallel test workers cleanly.
  const std::string lock_root = effective_overlay.empty() ? out_dir : effective_overlay;
  ScopedFlock flock_guard;
  if (auto lock_err = flock_guard.acquire(lock_root, entry.rel_obj_path); lock_err) {
    return lock_err;
  }

  // Re-check freshness now that we hold the cross-process lock.
  FileStatInfo pre_st = statRegularFile(target_path);
  if (pre_st.exists && pre_st.mtime_ns >= entry.dirty_since_ns) {
    stat_overlay_fresh_hits_.fetch_add(1, std::memory_order_relaxed);
    return hotswap::DemandCompileSummary{entry.rel_obj_path, target_path, /*compiled=*/false, 0.0};
  }

  if (entry.source_file.empty()) {
    return Error::make(ErrorCode::CompileError,
                       "demand compile failed for '" + entry.rel_obj_path +
                           "': no source file recorded in " + kDirtyTsvFilename);
  }

  fs::path src_path(entry.source_file);
  if (src_path.is_relative()) src_path = fs::path(out_dir) / src_path;
  std::string abs_source = src_path.lexically_normal().string();

  const std::string ctl_bin = findCtlBinary(ctl_binary_override_, out_dir);
  const std::string opt_flag = "--opt=" + resolveDemandOptLevel();

  std::vector<std::string> cmd;
  cmd.push_back(ctl_bin);
  cmd.push_back("compile");
  cmd.push_back("--out-dir");
  cmd.push_back(out_dir);
  if (!effective_overlay.empty()) {
    cmd.push_back("--overlay-dir");
    cmd.push_back(effective_overlay);
  } else {
    cmd.push_back("--in-place");
  }
  cmd.push_back("--no-pch");
  cmd.push_back(opt_flag);
  cmd.push_back("--json");
  cmd.push_back(abs_source);

  const auto t0 = std::chrono::steady_clock::now();
  SpawnResult sp = runSubprocessCapture(cmd);
  const auto elapsed_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  const double elapsed_ms = static_cast<double>(elapsed_ns) / 1e6;

  if (sp.spawn_errno != 0) {
    return Error::make(ErrorCode::CompileError,
                       "failed to spawn '" + ctl_bin + "' for demand compile of '" +
                           entry.rel_obj_path + "': " + std::strerror(sp.spawn_errno));
  }
  if (sp.exit_code != 0) {
    return Error::make(ErrorCode::CompileError,
                       "demand compile failed for '" + entry.rel_obj_path + "' (exit " +
                           std::to_string(sp.exit_code) + "): " + sp.output);
  }

  // Verify the exact expected target `.o` was actually produced/updated (guards against
  // multi-target `.cc` rules where `llvmvm-ctl compile` emits a different `.o` path).
  const std::string produced = extractJsonProducedOutput(sp.output);
  const FileStatInfo post_st = statRegularFile(target_path);
  const bool produced_matches =
      !produced.empty() && toAbsNormalized(produced) == toAbsNormalized(target_path);
  const bool stat_updated =
      post_st.exists &&
      (!pre_st.exists || post_st.ino != pre_st.ino || post_st.mtime_ns != pre_st.mtime_ns ||
       post_st.size != pre_st.size);
  if (!post_st.exists || (!produced.empty() && !produced_matches) ||
      (produced.empty() && !stat_updated)) {
    std::string detail = produced.empty()
                             ? ("expected '" + target_path + "' to be updated")
                             : ("produced '" + produced + "' instead of expected '" + target_path +
                                "'");
    return Error::make(ErrorCode::CompileError,
                       "demand compile target mismatch for '" + entry.rel_obj_path + "': " +
                           detail);
  }

  bumpFileMtimeFloor(target_path, entry.dirty_since_ns);

  stat_demand_compiled_.fetch_add(1, std::memory_order_relaxed);
  stat_demand_compile_ns_.fetch_add(elapsed_ns, std::memory_order_relaxed);
  if (!isDemandCompileQuiet()) {
    std::fprintf(stderr, "[llvmvm:demand-compile] %s (%.1f ms, local)\n",
                 entry.rel_obj_path.c_str(), elapsed_ms);
  }
  return hotswap::DemandCompileSummary{entry.rel_obj_path, target_path, /*compiled=*/true,
                                       elapsed_ms};
}

Result<hotswap::DemandCompileSummary> DemandCompiler::compileEntryViaRpc(
    const DirtyObjEntry& entry,
    const std::string& effective_overlay,
    const std::string& control_sock) {
  const std::string out_dir = entry.out_dir_abs.empty() ? abs_base_dir_ : entry.out_dir_abs;
  const std::string target_path =
      (!effective_overlay.empty()
           ? (fs::path(effective_overlay) / entry.rel_obj_path)
           : (fs::path(out_dir) / entry.rel_obj_path))
          .lexically_normal()
          .string();

  auto obj_mu = getObjectMutex(target_path);
  std::lock_guard<std::mutex> inproc_lock(*obj_mu);

  FileStatInfo st = statRegularFile(target_path);
  if (st.exists && st.mtime_ns >= entry.dirty_since_ns) {
    stat_overlay_fresh_hits_.fetch_add(1, std::memory_order_relaxed);
    return hotswap::DemandCompileSummary{entry.rel_obj_path, target_path, /*compiled=*/false, 0.0};
  }

  hotswap::json::Value params = hotswap::json::Value::object();
  params["rel_obj_path"] = entry.rel_obj_path;

  hotswap::json::Value req = hotswap::json::Value::object();
  req["jsonrpc"] = "2.0";
  req["id"] = 1;
  req["method"] = "demand_compile";
  req["params"] = std::move(params);

  const auto t0 = std::chrono::steady_clock::now();
  auto rpc_res =
      hotswap::ControlClient::sendRequest(control_sock, hotswap::json::dump(req), kDemandRpcTimeoutMs);
  const auto elapsed_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  const double elapsed_ms = static_cast<double>(elapsed_ns) / 1e6;

  if (!rpc_res.ok()) {
    return Error::make(ErrorCode::CompileError,
                       "demand_compile RPC to '" + control_sock + "' failed for '" +
                           entry.rel_obj_path + "': " + rpc_res.error().message);
  }

  auto parsed = hotswap::json::parse(rpc_res.value());
  if (!parsed.ok() || !parsed.value().isObject()) {
    return Error::make(ErrorCode::CompileError,
                       "invalid demand_compile JSON-RPC response for '" + entry.rel_obj_path + "'");
  }
  if (const auto* err = parsed.value().get("error"); err && err->isObject()) {
    const auto* msg = err->get("message");
    return Error::make(ErrorCode::CompileError,
                       "demand_compile RPC error for '" + entry.rel_obj_path + "': " +
                           (msg && msg->isString() ? msg->asString() : std::string("unknown error")));
  }
  const auto* result_v = parsed.value().get("result");
  if (!result_v || !result_v->isObject()) {
    return Error::make(ErrorCode::CompileError,
                       "demand_compile RPC missing result object for '" + entry.rel_obj_path + "'");
  }

  hotswap::DemandCompileSummary summary;
  summary.rel_obj_path = entry.rel_obj_path;
  if (const auto* op = result_v->get("output_path"); op && op->isString()) {
    summary.output_path = op->asString();
  } else {
    summary.output_path = target_path;
  }
  if (const auto* c = result_v->get("compiled"); c && c->isBool()) {
    summary.compiled = c->asBool();
  }
  if (const auto* ms = result_v->get("elapsed_ms"); ms && ms->isNumber()) {
    summary.elapsed_ms = ms->asDouble();
  } else {
    summary.elapsed_ms = elapsed_ms;
  }

  // Verify the expected file is actually visible locally after the RPC succeeded.
  FileStatInfo post_st = statRegularFile(target_path);
  if (!post_st.exists || post_st.mtime_ns < entry.dirty_since_ns) {
    return Error::make(ErrorCode::CompileError,
                       "demand_compile RPC succeeded for '" + entry.rel_obj_path +
                           "' but expected output '" + target_path + "' is missing or stale");
  }

  stat_rpc_compiles_.fetch_add(1, std::memory_order_relaxed);
  if (summary.compiled) {
    stat_demand_compiled_.fetch_add(1, std::memory_order_relaxed);
    stat_demand_compile_ns_.fetch_add(elapsed_ns, std::memory_order_relaxed);
    if (!isDemandCompileQuiet()) {
      std::fprintf(stderr, "[llvmvm:demand-compile] %s (%.1f ms, rpc)\n",
                   entry.rel_obj_path.c_str(), elapsed_ms);
    }
  } else {
    stat_overlay_fresh_hits_.fetch_add(1, std::memory_order_relaxed);
  }
  return summary;
}

Result<hotswap::DemandCompileSummary> DemandCompiler::handleRpcRequest(
    const hotswap::DemandCompileRequest& req) {
  if (!isSafeRelativePath(req.rel_obj_path)) {
    return Error::make(ErrorCode::InvalidArgument,
                       "demand_compile requires a safe relative object path");
  }
  const std::string rel = normalizeRelPath(req.rel_obj_path);

  // Strict server-side allowlist: only entries present in the server's own TSV AND
  // manifest (when open) may be compiled; client path/source overrides are never honored.
  refreshDirtyList();

  DirtyObjEntry entry;
  {
    std::shared_lock<std::shared_mutex> slock(dirty_mu_);
    auto it = dirty_by_rel_obj_.find(rel);
    if (it == dirty_by_rel_obj_.end()) {
      return Error::make(ErrorCode::InvalidArgument,
                         "demand_compile rejected: '" + rel + "' is not in server's " +
                             kDirtyTsvFilename);
    }
    entry = it->second;
  }

  if (manifest_ && manifest_->isOpen()) {
    std::lock_guard<std::mutex> rlock(resolve_mu_);
    ensureManifestPathIndexLocked();
    if (!rel_obj_to_modules_.contains(rel)) {
      return Error::make(ErrorCode::InvalidArgument,
                         "demand_compile rejected: '" + rel + "' is not a manifest object");
    }
  }

  return compileEntryLocal(entry, abs_overlay_dir_);
}

void DemandCompiler::ensureManifestPathIndexLocked() {
  if (rel_index_built_) return;
  rel_index_built_ = true;
  if (!manifest_ || !manifest_->isOpen()) return;
  const uint32_t count = manifest_->moduleCount();
  for (uint32_t i = 0; i < count; ++i) {
    auto desc_opt = manifest_->getModule(static_cast<ModuleId>(i));
    if (!desc_opt) continue;
    std::string rel = relativeObjectPath(*desc_opt);
    if (!rel.empty()) {
      rel_obj_to_modules_[std::move(rel)].push_back(desc_opt->module_id);
    }
  }
}

void DemandCompiler::scanObjectSymbolsLocked(const std::string& rel_obj_path,
                                             const std::string& obj_path) {
  FileStatInfo st = statRegularFile(obj_path);
  if (!st.exists) return;
  auto it = scanned_obj_mtime_ns_.find(rel_obj_path);
  if (it != scanned_obj_mtime_ns_.end() && it->second == st.mtime_ns) {
    return;
  }
  std::vector<std::string> syms;
  collectObjectDefinedSymbols(obj_path, syms);
  for (const auto& s : syms) {
    extra_sym_to_rel_obj_[s] = rel_obj_path;
  }
  scanned_obj_mtime_ns_[rel_obj_path] = st.mtime_ns;
}

Result<std::vector<ModuleId>> DemandCompiler::tryResolveUnresolved(std::string_view symbol_name) {
  maybeRefreshDirtyList();
  if (dirty_count_.load(std::memory_order_acquire) == 0 || !manifest_ || !manifest_->isOpen()) {
    return std::vector<ModuleId>{};
  }

  const std::string query_sym = stripQuerySymbolDecorations(symbol_name);
  if (query_sym.empty()) return std::vector<ModuleId>{};

  // Snapshot dirty entries without holding resolve_mu_ across dirty_mu_.
  std::vector<DirtyObjEntry> snapshot;
  {
    std::shared_lock<std::shared_mutex> slock(dirty_mu_);
    snapshot.reserve(dirty_by_rel_obj_.size());
    for (const auto& [_, e] : dirty_by_rel_obj_) snapshot.push_back(e);
  }
  if (snapshot.empty()) return std::vector<ModuleId>{};

  // Fast cache hit if an already-compiled D_lazy object defined this symbol.
  {
    std::lock_guard<std::mutex> rlock(resolve_mu_);
    ensureManifestPathIndexLocked();
    if (auto it = extra_sym_to_rel_obj_.find(query_sym); it != extra_sym_to_rel_obj_.end()) {
      auto mit = rel_obj_to_modules_.find(it->second);
      if (mit != rel_obj_to_modules_.end() && !mit->second.empty()) {
        // Ensure still fresh if dirty_since_ns advanced.
        std::string matched_rel = it->second;
        std::vector<ModuleId> mods = mit->second;
        auto dit = std::find_if(snapshot.begin(), snapshot.end(),
                                [&](const DirtyObjEntry& e) { return e.rel_obj_path == matched_rel; });
        if (dit != snapshot.end()) {
          DirtyObjEntry entry = *dit;
          // Release resolve_mu_ before compiling.
          // (Already copied entry and mods.)
          // Check freshness outside lock below.
          // Fast path if still fresh on disk:
          const std::string out_dir =
              entry.out_dir_abs.empty() ? abs_base_dir_ : entry.out_dir_abs;
          const std::string target_path =
              (!abs_overlay_dir_.empty()
                   ? (fs::path(abs_overlay_dir_) / entry.rel_obj_path)
                   : (fs::path(out_dir) / entry.rel_obj_path))
                  .lexically_normal()
                  .string();
          FileStatInfo st = statRegularFile(target_path);
          if (st.exists && st.mtime_ns >= entry.dirty_since_ns) {
            stat_unresolved_hits_.fetch_add(1, std::memory_order_relaxed);
            return mods;
          }
        }
      }
    }
  }

  const std::vector<std::string> tokens = extractSymbolTokens(query_sym);
  const size_t max_cands = maxUnresolvedCandidates();

  struct RankedCandidate {
    int score = 0;
    DirtyObjEntry entry;
  };
  std::vector<RankedCandidate> ranked;
  {
    std::lock_guard<std::mutex> rlock(resolve_mu_);
    ensureManifestPathIndexLocked();
    const bool small_dirty_set = snapshot.size() <= max_cands;
    ranked.reserve(snapshot.size());
    for (const auto& entry : snapshot) {
      if (!rel_obj_to_modules_.contains(entry.rel_obj_path)) continue;
      int score = small_dirty_set ? 1 : 0;
      for (const auto& tok : tokens) {
        if (tok == entry.norm_stem) {
          score += 100;
        } else if (tok.size() >= 4 && entry.norm_stem.size() >= 4 &&
                   (entry.norm_stem.find(tok) != std::string::npos ||
                    tok.find(entry.norm_stem) != std::string::npos)) {
          score += 40;
        } else if (tok.size() >= 4 && entry.norm_path.find(tok) != std::string::npos) {
          score += 15;
        }
      }
      if (score > 0) {
        ranked.push_back(RankedCandidate{score, entry});
      }
    }
  }

  std::stable_sort(ranked.begin(), ranked.end(), [](const RankedCandidate& a,
                                                    const RankedCandidate& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.entry.rel_obj_path < b.entry.rel_obj_path;
  });
  if (ranked.size() > max_cands) ranked.resize(max_cands);

  for (const auto& cand : ranked) {
    auto fresh_res = ensureEntryFresh(cand.entry, /*allow_rpc=*/true);
    if (!fresh_res.ok()) return fresh_res.error();

    std::lock_guard<std::mutex> rlock(resolve_mu_);
    scanObjectSymbolsLocked(cand.entry.rel_obj_path, fresh_res.value().output_path);
    auto it = extra_sym_to_rel_obj_.find(query_sym);
    if (it != extra_sym_to_rel_obj_.end() && it->second == cand.entry.rel_obj_path) {
      auto mit = rel_obj_to_modules_.find(cand.entry.rel_obj_path);
      if (mit != rel_obj_to_modules_.end() && !mit->second.empty()) {
        stat_unresolved_hits_.fetch_add(1, std::memory_order_relaxed);
        return mit->second;
      }
    }
  }

  return std::vector<ModuleId>{};
}

DemandCompileStats DemandCompiler::stats() const {
  DemandCompileStats out;
  out.dirty_entries = dirty_count_.load(std::memory_order_acquire);
  out.demand_compiled = stat_demand_compiled_.load(std::memory_order_relaxed);
  out.overlay_fresh_hits = stat_overlay_fresh_hits_.load(std::memory_order_relaxed);
  out.rpc_compiles = stat_rpc_compiles_.load(std::memory_order_relaxed);
  out.unresolved_hits = stat_unresolved_hits_.load(std::memory_order_relaxed);
  out.demand_compile_ms =
      static_cast<double>(stat_demand_compile_ns_.load(std::memory_order_relaxed)) / 1e6;
  return out;
}

}  // namespace llvmvm::jit
