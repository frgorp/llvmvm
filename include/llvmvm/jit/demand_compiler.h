#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/control_server.h"
#include "llvmvm/index/manifest_reader.h"

namespace llvmvm::jit {

struct DemandCompileStats {
  uint64_t dirty_entries = 0;       // Entries currently loaded from .llvmvm_dirty_objs.tsv
  uint64_t demand_compiled = 0;     // Objects compiled on demand in this process
  uint64_t overlay_fresh_hits = 0;  // Dirty entries already fresh on disk/overlay
  uint64_t rpc_compiles = 0;        // Compiles proxied via demand_compile ControlServer RPC
  uint64_t unresolved_hits = 0;     // Unresolved symbols recovered from D_lazy candidates
  double demand_compile_ms = 0.0;   // Cumulative wall time spent compiling on demand
};

// ABI-sound on-demand compiler for deferred dirty objects (`D_lazy`).
//
// Tracks `.llvmvm_dirty_objs.tsv` (written atomically by `llvmvm-ctl build-objs --lazy-dirty`)
// in `<overlay_dir>` and `<base_dir>`. Before JITEngine reads or cache-checks a manifest
// module, `isDirty()` / `ensureFresh()` checks whether that object is deferred-dirty and, if
// its overlay (or in-place) `.o` is missing or older than `dirty_since_ns`, compiles it on
// demand (locally via `llvmvm-ctl compile` under per-object mutex + cross-process flock, or
// via `demand_compile` JSON-RPC to `LLVMVM_CONTROL_SOCK` when explicitly configured via
// `LLVMVM_DEMAND_COMPILE_VIA_RPC=1`).
//
// Lightweight to construct unconditionally: spawns zero threads, retains zero file
// descriptors, and short-circuits when `.llvmvm_dirty_objs.tsv` is absent.
class DemandCompiler {
 public:
  DemandCompiler(const index::ManifestReader* manifest,
                 std::string base_dir,
                 std::string overlay_dir = {},
                 std::string ctl_binary_override = {});
  ~DemandCompiler();

  DemandCompiler(const DemandCompiler&) = delete;
  DemandCompiler& operator=(const DemandCompiler&) = delete;

  // Records this process's own ControlServer socket path so a server never self-RPCs.
  // Automatically ignored in forked children (checked against getpid()).
  void setSelfControlSocket(std::string socket_path);

  // Updates the non-owning manifest pointer after an in-place manifest reload (FR-021).
  void setManifest(const index::ManifestReader* manifest);

  // Unthrottled refresh: re-stats `.llvmvm_dirty_objs.tsv` in overlay_dir / base_dir and
  // reloads whenever (path, mtime, size) changes or the file appears/disappears.
  void refreshDirtyList() const;

  // True if any deferred dirty objects are currently tracked (auto-refreshes lazily).
  bool hasDirtyObjects() const;

  // Read-only check: true if `desc` maps to a relative object path currently listed in
  // `.llvmvm_dirty_objs.tsv`. Used by JITEngine to bypass stale manifest content_sha256
  // cache checks both before and after demand compilation.
  bool isDirty(const index::ModuleDescriptor& desc) const;

  // Ensures `desc`'s backing `.o` is fresh relative to its `dirty_since_ns` timestamp.
  // - Returns Ok(false) if `desc` is NOT listed in `.llvmvm_dirty_objs.tsv`.
  // - Returns Ok(true) if `desc` IS listed and its overlay/base `.o` is now fresh.
  // - Returns Error if demand compilation failed (caller must fail loudly).
  Result<bool> ensureFresh(const index::ModuleDescriptor& desc);

  // Unresolved strong-symbol fallback when `D_lazy` is non-empty:
  // Demangles `symbol_name`, ranks `D_lazy` entries by normalized scope/stem match,
  // demand-compiles top candidates, inspects their defined symbols, and returns the
  // manifest ModuleId(s) for the matching object (may return >1 for split-LTO sub-modules).
  // Returns an empty vector if no candidate defines `symbol_name`.
  Result<std::vector<ModuleId>> tryResolveUnresolved(std::string_view symbol_name);

  // Handles ControlServer's `demand_compile` JSON-RPC locally in the unsandboxed server.
  Result<hotswap::DemandCompileSummary> handleRpcRequest(
      const hotswap::DemandCompileRequest& req);

  // Resolves `desc` to its normalized relative object path under `base_dir_`
  // (handles both direct `.o` files and GNU thin-archive member `.o` files).
  std::string relativeObjectPath(const index::ModuleDescriptor& desc) const;

  DemandCompileStats stats() const;

 private:
  struct DirtyObjEntry {
    std::string rel_obj_path;
    std::string source_file;
    std::string out_dir_abs;
    int64_t dirty_since_ns = 0;
    std::string norm_stem;  // Lowercased alphanumeric filename stem for symbol matching
    std::string norm_path;  // Lowercased alphanumeric full rel path for scope matching
  };

  void maybeRefreshDirtyList() const;
  bool isSelfControlSocket(std::string_view sock) const;
  std::shared_ptr<std::mutex> getObjectMutex(const std::string& key) const;
  Result<hotswap::DemandCompileSummary> ensureEntryFresh(const DirtyObjEntry& entry,
                                                         bool allow_rpc);
  Result<hotswap::DemandCompileSummary> compileEntryLocal(const DirtyObjEntry& entry,
                                                          const std::string& effective_overlay);
  Result<hotswap::DemandCompileSummary> compileEntryViaRpc(const DirtyObjEntry& entry,
                                                           const std::string& effective_overlay,
                                                           const std::string& control_sock);
  void ensureManifestPathIndexLocked();
  void scanObjectSymbolsLocked(const std::string& rel_obj_path, const std::string& obj_path);

  const index::ManifestReader* manifest_ = nullptr;
  std::string abs_base_dir_;
  std::string abs_overlay_dir_;
  std::string ctl_binary_override_;

  mutable std::shared_mutex dirty_mu_;
  mutable std::atomic<size_t> dirty_count_{0};
  mutable std::atomic<int64_t> last_stat_mono_ns_{0};
  mutable std::string active_tsv_path_;
  mutable int64_t active_tsv_mtime_ns_ = -1;
  mutable int64_t active_tsv_size_ = -1;
  mutable std::unordered_map<std::string, DirtyObjEntry> dirty_by_rel_obj_;

  mutable std::mutex obj_locks_mu_;
  mutable std::unordered_map<std::string, std::shared_ptr<std::mutex>> obj_locks_;

  std::mutex resolve_mu_;
  bool rel_index_built_ = false;
  std::unordered_map<std::string, std::vector<ModuleId>> rel_obj_to_modules_;
  std::unordered_map<std::string, std::string> extra_sym_to_rel_obj_;
  std::unordered_map<std::string, int64_t> scanned_obj_mtime_ns_;

  mutable std::mutex self_sock_mu_;
  std::string self_control_socket_;
  int32_t self_control_owner_pid_ = 0;

  std::atomic<uint64_t> stat_demand_compiled_{0};
  std::atomic<uint64_t> stat_overlay_fresh_hits_{0};
  std::atomic<uint64_t> stat_rpc_compiles_{0};
  std::atomic<uint64_t> stat_unresolved_hits_{0};
  std::atomic<int64_t> stat_demand_compile_ns_{0};
};

}  // namespace llvmvm::jit
