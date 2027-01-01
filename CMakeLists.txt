cmake_minimum_required(VERSION 3.24)
project(llvmvm VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to an LLVM 23 installation via LLVMVM_LLVM_DIR or ~/.cache/llvmvm/llvm-23-install
if(NOT DEFINED LLVM_DIR OR "${LLVM_DIR}" STREQUAL "")
  if(DEFINED ENV{LLVMVM_LLVM_DIR} AND EXISTS "$ENV{LLVMVM_LLVM_DIR}/LLVMConfig.cmake")
    set(LLVM_DIR "$ENV{LLVMVM_LLVM_DIR}" CACHE PATH "Path to LLVM 23 CMake config" FORCE)
  elseif(DEFINED ENV{HOME} AND EXISTS "$ENV{HOME}/.cache/llvmvm/llvm-23-install/lib/cmake/llvm/LLVMConfig.cmake")
    set(LLVM_DIR "$ENV{HOME}/.cache/llvmvm/llvm-23-install/lib/cmake/llvm" CACHE PATH "Path to LLVM 23 CMake config" FORCE)
  endif()
endif()

find_package(LLVM REQUIRED CONFIG)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION} at ${LLVM_DIR}")
if(LLVM_VERSION_MAJOR LESS 23)
  message(WARNING "llvmvm targets LLVM 23 for Chromium 147 bitcode parity; found LLVM ${LLVM_PACKAGE_VERSION}")
endif()

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBFFI REQUIRED IMPORTED_TARGET libffi)

# Common compiler warnings / flags
add_library(llvmvm_compile_opts INTERFACE)
target_include_directories(llvmvm_compile_opts INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_include_directories(llvmvm_compile_opts SYSTEM INTERFACE
  ${LLVM_INCLUDE_DIRS}
)
target_compile_definitions(llvmvm_compile_opts INTERFACE ${LLVM_DEFINITIONS_LIST})
target_compile_options(llvmvm_compile_opts INTERFACE
  -Wall -Wextra -Wno-unused-parameter
  $<$<CXX_COMPILER_ID:GNU>:-Wno-maybe-uninitialized>
  -fno-omit-frame-pointer
)

# Helper target for linking LLVM 23 dylib (or component libs fallback)
add_library(llvmvm_llvm_deps INTERFACE)
if(TARGET LLVM)
  target_link_libraries(llvmvm_llvm_deps INTERFACE LLVM)
else()
  llvm_map_components_to_libnames(_llvm_libs
    Core Support BitReader BitWriter IRReader Object Passes
    OrcJIT JITLink ExecutionEngine MCJIT Target TargetParser
    X86CodeGen X86AsmParser X86Desc X86Info X86Disassembler
    TransformUtils ScalarOpts InstCombine IPO Demangle
  )
  target_link_libraries(llvmvm_llvm_deps INTERFACE ${_llvm_libs})
endif()

# Ensure libLLVM-23.so is found at runtime regardless of LD_LIBRARY_PATH
set(CMAKE_BUILD_RPATH "${LLVM_LIBRARY_DIRS}")
set(CMAKE_INSTALL_RPATH "${LLVM_LIBRARY_DIRS}")

# Modular component libraries (strict acyclic DAG; each subdir owned by its worker)
add_subdirectory(src/core)
add_subdirectory(src/index)
add_subdirectory(src/hotswap)
add_subdirectory(src/ir)
add_subdirectory(src/interp)
add_subdirectory(src/jit)
add_subdirectory(src/vm)
add_subdirectory(src/tools)

include(CTest)
if(BUILD_TESTING AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/CMakeLists.txt")
  add_subdirectory(tests)
endif()
