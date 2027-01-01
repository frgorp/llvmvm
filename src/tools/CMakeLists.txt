# CLI executables
add_executable(llvmvm-index llvmvm_index_main.cpp)
target_link_libraries(llvmvm-index PRIVATE llvmvm_index)

add_executable(llvmvm-ctl llvmvm_ctl_main.cpp)
target_link_libraries(llvmvm-ctl PRIVATE llvmvm_hotswap)

add_executable(llvmvm llvmvm_main.cpp)
target_link_libraries(llvmvm PRIVATE llvmvm_vm)
# Export symbols needed if guest code dynamically resolves VM hooks, while keeping
# libLLVM-23.so privately resolved through RuntimeShims' ExternalLibraryPool.
set_target_properties(llvmvm PROPERTIES ENABLE_EXPORTS ON)
