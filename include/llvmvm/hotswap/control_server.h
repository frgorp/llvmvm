#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "llvmvm/core/config.h"
#include "llvmvm/core/types.h"
#include "llvmvm/hotswap/hotswap_manager.h"
#include "llvmvm/hotswap/metadata_store.h"

namespace llvmvm::hotswap {

struct ProcessDescriptor {
  int32_t pid = 0;
  int32_t ppid = 0;
  std::string session_id;
  ProcessRole role = ProcessRole::Standalone;
  std::string socket_path;
  std::string manifest_path;
  std::string cmdline;
  uint64_t started_at_epoch_sec = 0;
  EpochId epoch = 0;
  uint64_t swaps = 0;
  uint64_t loaded_modules = 0;
};

// Result of the `symbolize` RPC for one address.
struct SymbolizedAddress {
  std::string symbol;
  std::string demangled;
  std::string module;
  uint64_t offset = 0;
  GenerationId generation = 1;
};

// Summary returned by the `preload_warmset` JSON-RPC on passive pre-main() zygotes.
struct WarmsetPreloadSummary {
  size_t requested_modules = 0;
  size_t matched_modules = 0;
  size_t materialized_modules = 0;
  size_t linked_modules = 0;
  size_t upgraded_slots = 0;
  size_t skipped_errors = 0;
  double elapsed_ms = 0.0;
  bool manifest_reloaded = false;
};

// Request payload for the `demand_compile` JSON-RPC (FR-017b).
struct DemandCompileRequest {
  std::string rel_obj_path;
  std::string source_file;
  std::string out_dir;
  std::string overlay_dir;
  int64_t dirty_since_ns = 0;
};

// Summary returned by the `demand_compile` JSON-RPC.
struct DemandCompileSummary {
  std::string rel_obj_path;
  std::string output_path;
  bool compiled = false;
  double elapsed_ms = 0.0;
};

// Summary returned by the `save_warmset` JSON-RPC (FR-022b).
struct SaveWarmsetSummary {
  std::string path;
  size_t modules = 0;
  size_t symbols = 0;
  bool saved = false;
  double elapsed_ms = 0.0;
};

// Unix domain socket JSON-RPC 2.0 server + process registry for live hotswap control.
// Safe across Chromium's Zygote fork() via explicit beforeFork/afterForkParent/afterForkChild.
class ControlServer {
 public:
  ControlServer(const VMConfig& cfg,
                MetadataStore* metadata,
                HotswapManager* hotswap);
  ~ControlServer();

  ControlServer(const ControlServer&) = delete;
  ControlServer& operator=(const ControlServer&) = delete;

  // Resolves code addresses for the `symbolize` RPC. Set before start().
  using Symbolizer = std::function<std::optional<SymbolizedAddress>(uint64_t address)>;
  void setSymbolizer(Symbolizer symbolizer) { symbolizer_ = std::move(symbolizer); }

  // Optional hook invoked after a successful `swap` JSON-RPC with the swapped input
  // bitcode paths and SwapResult (e.g. passive zygote stamp refresh & deferred ctors).
  using PostSwapCallback = std::function<void(const std::vector<std::string>& swapped_paths,
                                              const SwapResult& result)>;
  void setPostSwapCallback(PostSwapCallback cb) { post_swap_cb_ = std::move(cb); }

  // Optional hook for incremental warmset growth (`preload_warmset` RPC on passive zygotes).
  using PreloadWarmsetCallback = std::function<Result<WarmsetPreloadSummary>(
      const std::vector<std::string>& paths,
      const std::vector<std::string>& modules,
      const std::vector<std::string>& symbols,
      bool reload_manifest)>;
  void setPreloadWarmsetCallback(PreloadWarmsetCallback cb) {
    preload_warmset_cb_ = std::move(cb);
  }

  // Optional hook for on-demand compilation of deferred dirty objects (`demand_compile` RPC).
  using DemandCompileCallback =
      std::function<Result<DemandCompileSummary>(const DemandCompileRequest& req)>;
  void setDemandCompileCallback(DemandCompileCallback cb) {
    demand_compile_cb_ = std::move(cb);
  }

  // Optional hook for live warmset snapshotting (`save_warmset` RPC on any running VM).
  using SaveWarmsetCallback =
      std::function<Result<SaveWarmsetSummary>(const std::string& path, size_t min_modules)>;
  void setSaveWarmsetCallback(SaveWarmsetCallback cb) {
    save_warmset_cb_ = std::move(cb);
  }

  Error start();
  void stop();

  // Single-threaded passive mode for pre-main() test zygote poll() loops (zero threads).
  Error startPassive();
  int listenFd() const;
  void handleIncomingClient(int timeout_ms = 1000);
  void stopPassive();

  // pthread_atfork hooks so forked Chromium children close parent's FD and spawn
  // their own proc-<child_pid>.sock cleanly.
  void beforeFork();
  void afterForkParent();
  void afterForkChild();

  const std::string& socketPath() const { return socket_path_; }
  const std::string& sessionId() const { return session_id_; }

  // Refreshes proc-<pid>.json descriptor on disk.
  void updateProcessDescriptor();

 private:
  void acceptLoop();
  void handleClient(int client_fd);
  std::string handleJsonRpcRequest(std::string_view line);
  void writeDescriptorFile();
  void removeDescriptorFiles();
  ProcessRole detectCurrentRole() const;
  std::string readSelfCmdline() const;

  VMConfig cfg_;
  MetadataStore* metadata_;
  HotswapManager* hotswap_;
  Symbolizer symbolizer_;
  PostSwapCallback post_swap_cb_;
  PreloadWarmsetCallback preload_warmset_cb_;
  DemandCompileCallback demand_compile_cb_;
  SaveWarmsetCallback save_warmset_cb_;

  std::string session_id_;
  std::string session_dir_;
  std::string socket_path_;
  std::string desc_path_;

  mutable std::mutex srv_mu_;
  int listen_fd_ = -1;
  int wake_pipe_[2] = {-1, -1};
  std::atomic<bool> running_{false};
  bool passive_ = false;
  bool deferred_for_zygote_ = false;
  bool after_zygote_fork_ = false;
  std::atomic<ProcessRole> last_written_role_{ProcessRole::Standalone};
  std::unique_ptr<std::thread> server_thread_;
  uint64_t started_at_sec_ = 0;
  int32_t owner_pid_ = 0;
};

// Client helpers used by `llvmvm-ctl` to discover running VM processes and send JSON-RPC.
class ControlClient {
 public:
  static std::vector<ProcessDescriptor> listProcesses(
      const std::string& control_base_dir,
      const std::string& session_filter = "");

  static Result<std::string> sendRequest(const std::string& socket_path,
                                         const std::string& json_request,
                                         int timeout_ms = 30000);
};

}  // namespace llvmvm::hotswap
