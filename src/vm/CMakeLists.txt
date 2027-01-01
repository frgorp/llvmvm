# Unified VM facade library
add_library(llvmvm_vm STATIC
  vm.cpp
  test_zygote.cpp
  zygote_fd_util.cpp
)
target_link_libraries(llvmvm_vm PUBLIC
  llvmvm_core
  llvmvm_index
  llvmvm_hotswap
  llvmvm_ir
  llvmvm_interp
  llvmvm_jit
)
