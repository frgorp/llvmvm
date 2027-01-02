# Core types, config, and VMArena library
add_library(llvmvm_core STATIC
  types.cpp
  config.cpp
  arena.cpp
  bump_arena.cpp
)
target_link_libraries(llvmvm_core PUBLIC
  llvmvm_compile_opts
  Threads::Threads
)
