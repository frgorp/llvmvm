# Trampolines, metadata store, hotswap manager, and control server library
add_library(llvmvm_hotswap STATIC
  trampoline_table.cpp
  metadata_store.cpp
  hotswap_manager.cpp
  control_server.cpp
)
target_link_libraries(llvmvm_hotswap PUBLIC
  llvmvm_core
  Threads::Threads
  ${CMAKE_DL_LIBS}
)
