# Tier 0 LLVM IR interpreter and bidirectional libffi bridge library
add_library(llvmvm_interp STATIC
  value.cpp
  ffi_bridge.cpp
  interpreter.cpp
)
target_link_libraries(llvmvm_interp PUBLIC
  llvmvm_core
  llvmvm_hotswap
  llvmvm_llvm_deps
  PkgConfig::LIBFFI
)
