# Multi-module bitcode loader and IR rewrite passes library
add_library(llvmvm_ir STATIC
  loader.cpp
  passes.cpp
)
target_link_libraries(llvmvm_ir PUBLIC
  llvmvm_core
  llvmvm_hotswap
  llvmvm_llvm_deps
)
