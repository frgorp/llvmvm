# Lazy ORC JIT, ObjectCache, RuntimeShims, and InitRunner library
add_library(llvmvm_jit STATIC
  object_cache.cpp
  runtime_shims.cpp
  init_runner.cpp
  demand_compiler.cpp
  jit_engine.cpp
  symbol_registry.cpp
  crash_handler.cpp
)
target_link_libraries(llvmvm_jit PUBLIC
  llvmvm_core
  llvmvm_index
  llvmvm_ir
  llvmvm_hotswap
  llvmvm_llvm_deps
  ${CMAKE_DL_LIBS}
)
