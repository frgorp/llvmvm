#pragma once

#include <bit>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "llvmvm/core/types.h"

namespace llvmvm {

namespace jit {
struct WarmsetData;
}

// Local wire format: header, one byte per SCM_RIGHTS chunk, then payload.
// The payload ends with fd_count little-endian uint32_t target descriptor numbers.
inline constexpr char kZygoteMagic[] = "ZYG2";
inline constexpr uint32_t kMaxZygoteFds = 4096;
inline constexpr uint32_t kFdChunkSize = 64;  // Below Linux's SCM_MAX_FD limit.
struct ZygoteHeader {
  char magic[4] = {'Z', 'Y', 'G', '2'};
  uint32_t payload_len = 0;
  uint32_t fd_count = 0;
};
static_assert(sizeof(ZygoteHeader) == 12);
static_assert(std::endian::native == std::endian::little);

struct InheritedFd {
  int src_fd = -1;
  int target_fd = -1;
  bool owned = true;
};

// Collect exec-visible descriptors, borrowing the originals so local fallback is safe.
// Record std_closed before opening the socket. Closed stdio gets owned /dev/null FDs.
bool collectInheritedFds(int exclude_sock_fd, const bool std_closed[3],
                         std::vector<InheritedFd>& out);
void closeInheritedFds(std::vector<InheritedFd>& fds);

bool sendFdsChunked(int sock, const std::vector<InheritedFd>& fds,
                    std::chrono::steady_clock::time_point deadline);
// Received sources are owned and close-on-exec. Set their targets from the payload.
bool recvFdsChunked(int sock, uint32_t count, std::vector<InheritedFd>& out,
                    std::chrono::steady_clock::time_point deadline);

// Consumes the received sources. Close server sockets first to avoid target collisions.
// A child must exit immediately on failure, as some descriptors may have been installed.
bool installFdsInChild(std::vector<InheritedFd>& fds);

bool isEligibleSubprocType(std::string_view type_val, bool has_no_sandbox);

// Deduplicate modules and symbols in first-seen order. Leave out untouched on error.
Error mergeWarmsetFiles(const std::vector<std::string>& paths, jit::WarmsetData& out);

// Returns sorted regular `*.warmset` files inside `dir` (ignoring hidden & temp files).
std::vector<std::string> listWarmsetFilesInDir(const std::string& dir);

}  // namespace llvmvm
