#pragma once

#include <atomic>
#include <cstdint>
#include <sstream>
#include <string_view>

namespace llvmvm {

enum class LogLevel : uint8_t {
  Error = 0,
  Warn = 1,
  Info = 2,
  Debug = 3,
};

void setLogLevel(LogLevel level);
LogLevel getLogLevel();
bool isLogEnabled(LogLevel level);

void writeLogLine(LogLevel level, std::string_view component, std::string_view msg);

#define LLVMVM_LOG(level, component, expr)                            \
  do {                                                                \
    if (::llvmvm::isLogEnabled(level)) {                              \
      std::ostringstream _llvmvm_log_oss;                             \
      _llvmvm_log_oss << expr;                                        \
      ::llvmvm::writeLogLine(level, component, _llvmvm_log_oss.str()); \
    }                                                                 \
  } while (0)

#define LLVMVM_LOG_ERROR(comp, expr) LLVMVM_LOG(::llvmvm::LogLevel::Error, comp, expr)
#define LLVMVM_LOG_WARN(comp, expr)  LLVMVM_LOG(::llvmvm::LogLevel::Warn, comp, expr)
#define LLVMVM_LOG_INFO(comp, expr)  LLVMVM_LOG(::llvmvm::LogLevel::Info, comp, expr)
#define LLVMVM_LOG_DEBUG(comp, expr) LLVMVM_LOG(::llvmvm::LogLevel::Debug, comp, expr)

}  // namespace llvmvm
