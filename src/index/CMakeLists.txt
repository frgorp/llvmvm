# Parallel manifest indexer and mmap reader library
add_library(llvmvm_index STATIC
  indexer.cpp
  manifest_reader.cpp
)
target_link_libraries(llvmvm_index PUBLIC
  llvmvm_core
  llvmvm_llvm_deps
)
