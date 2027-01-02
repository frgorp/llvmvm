#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm {

enum class ReclaimMode : uint8_t {
  Pinned = 0,       // Keep retired generations mapped up to soft budget (safest + O(1) rollback)
  StackScan = 1,    // Active SIGRTMIN+5 stack sampling quiescent reclamation
};

struct VMConfig {
  // Inputs: either a pre-built *.llvmvm.manifest OR direct IR/bitcode/object files
  std::string manifest_path;
  std::vector<std::string> input_files;
  std::vector<std::string> external_libs;
  std::vector<std::string> rpaths;

  // Execution tiering
  TierPolicy tier_policy = TierPolicy::Tier1Only;
  uint32_t tier0_hot_threshold = 100;
  std::string interpret_filter_regex;  // Force matching symbols into Tier 0
  std::string trace_ir_regex;          // Trace IR instructions for matching Tier 0 functions
  bool allow_jit_fallback_from_tier0 = true;  // For inline asm in Tier 0

  // Arena & JIT tuning
  size_t arena_total_bytes = 2ULL * 1024 * 1024 * 1024;  // 2 GiB contiguous VA
  size_t trampoline_arena_bytes = 64ULL * 1024 * 1024;   // 64 MiB RX stubs
  size_t dispatch_table_bytes = 32ULL * 1024 * 1024;     // 32 MiB RW atomic slots
  uint32_t compile_threads = 0;                          // 0 = auto (min(16, hw_concurrency))
  bool enable_hugepages = true;                          // Back large JIT code slabs with 2 MiB pages
  uint8_t codegen_opt_level = 1;                         // 0=None, 1=Less(Fast), 2=Default, 3=Aggressive

  // Persistent object cache, isolated object overlay, & direct warmset preloading
  bool enable_object_cache = true;
  std::string object_cache_dir;  // Defaults to ~/.cache/llvmvm/objcache
  std::string obj_overlay_dir;   // Optional overlay dir checked before manifest baseDir()
  std::vector<std::string> preload_warmset_paths;  // Direct parallel preload before main()
  std::vector<std::string> preload_warmset_dirs;   // Directories of *.warmset to preload

  // Hotswap & control plane
  bool enable_control_server = true;
  std::string session_id;        // Inherited via LLVMVM_SESSION env var across Chrome subprocesses
  std::string control_dir;       // Defaults to $XDG_RUNTIME_DIR/llvmvm or /tmp/llvmvm-<uid>
  ReclaimMode reclaim_mode = ReclaimMode::Pinned;
  size_t retired_memory_budget_bytes = 256ULL * 1024 * 1024;

  // Crash & debugger support
  bool enable_crash_symbolizer = true;  // Print symbolized JIT backtraces on fatal signals
  bool enable_perf_map = false;         // Write /tmp/perf-<pid>.map for `perf`
  bool enable_gdb_jit = false;          // Register modules through the GDB JIT interface

  // Chrome & multi-process compatibility
  std::string virtual_exe_path;          // Path reported for readlink("/proc/self/exe")
  std::string entry_symbol = "main";
  bool interpose_malloc = false;         // Keep glibc malloc consistent with host .so libs
  ProcessRole role = ProcessRole::Standalone;
  bool verbose = false;

  // Guest program argv
  std::vector<std::string> guest_argv;
};

// Detects ProcessRole from Chrome CLI flags (--type=renderer/gpu-process/utility/zygote).
ProcessRole detectProcessRole(const std::vector<std::string>& argv,
                              bool is_chrome_launcher = false);

// Resolves default cache/control directories from environment.
std::string defaultObjectCacheDir();
std::string defaultControlBaseDir();

}  // namespace llvmvm
