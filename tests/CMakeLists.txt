# Owned by verifier — M1-M4 unit, integration, and Chromium verification suites.

find_package(Python3 COMPONENTS Interpreter REQUIRED)

# Helper function to register a C++ unit test target
function(llvmvm_add_unit_test target_name source_file)
  add_executable(${target_name} ${source_file})
  target_include_directories(${target_name} PRIVATE "${CMAKE_SOURCE_DIR}")
  target_link_libraries(${target_name} PRIVATE ${ARGN})
  add_test(NAME ${target_name} COMMAND ${target_name})
  set_tests_properties(${target_name} PROPERTIES LABELS "unit;m1")
endfunction()

llvmvm_add_unit_test(test_core_arena
  unit/test_core_arena.cpp
  llvmvm_core
)

llvmvm_add_unit_test(test_bump_arena
  unit/test_bump_arena.cpp
  llvmvm_core
)

llvmvm_add_unit_test(test_gtest_filter_matcher
  unit/test_gtest_filter_matcher.cpp
  llvmvm_core
)

llvmvm_add_unit_test(test_trampoline_metadata
  unit/test_trampoline_metadata.cpp
  llvmvm_hotswap
  llvmvm_core
)
set_tests_properties(test_trampoline_metadata PROPERTIES LABELS "unit;m2")

llvmvm_add_unit_test(test_index_manifest
  unit/test_index_manifest.cpp
  llvmvm_index
  llvmvm_core
)

llvmvm_add_unit_test(test_ir_passes_and_cache
  unit/test_ir_passes_and_cache.cpp
  llvmvm_ir
  llvmvm_jit
  llvmvm_hotswap
  llvmvm_core
)

llvmvm_add_unit_test(test_interp_stress
  unit/test_interp_stress.cpp
  llvmvm_interp
  llvmvm_hotswap
  llvmvm_core
)

# Helper function to register a Python integration / E2E test script
function(llvmvm_add_py_test test_name script_rel_path label_list timeout_sec)
  add_test(
    NAME ${test_name}
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/${script_rel_path}"
            --build-dir "${CMAKE_BINARY_DIR}"
  )
  set_tests_properties(${test_name} PROPERTIES
    LABELS "${label_list}"
    TIMEOUT ${timeout_sec}
  )
endfunction()

llvmvm_add_unit_test(test_symbol_registry
  unit/test_symbol_registry.cpp
  llvmvm_jit
  llvmvm_hotswap
  llvmvm_core
)
set_tests_properties(test_symbol_registry PROPERTIES LABELS "unit;m3")

llvmvm_add_unit_test(test_zygote_fd_util
  unit/test_zygote_fd_util.cpp
  llvmvm_vm
)
set_tests_properties(test_zygote_fd_util PROPERTIES LABELS "unit;m3")

# M1 Integration Gates
llvmvm_add_py_test(m1_multilang_tiers       integration/m1_multilang_tiers.py       "integration;m1" 120)
llvmvm_add_py_test(m1_interp_stress         integration/m1_interp_stress.py         "integration;m1" 120)
llvmvm_add_py_test(m1_index_chromium        integration/m1_index_chromium.py        "integration;m1" 120)
llvmvm_add_py_test(m1_index_incremental     integration/m1_index_incremental.py     "integration;m1" 120)
llvmvm_add_py_test(m1_object_cache          integration/m1_object_cache.py          "integration;m1" 120)
llvmvm_add_py_test(m1_prewarm_cache         integration/m1_prewarm_cache.py         "integration;m1" 120)
llvmvm_add_py_test(m1_objcache_invalidation integration/m1_objcache_invalidation.py "integration;m1" 120)
llvmvm_add_py_test(m1_lazy_stubs_stress     integration/m1_lazy_stubs_stress.py     "integration;m1" 120)
llvmvm_add_py_test(m1_build_objs            integration/m1_build_objs.py            "integration;m1" 120)

# M2 Integration Gates
llvmvm_add_py_test(m2_mt_hotswap_stress integration/m2_mt_hotswap_stress.py "integration;m2" 120)
llvmvm_add_py_test(m2_abi_rejection     integration/m2_abi_rejection.py     "integration;m2" 120)
llvmvm_add_py_test(m2_atomic_multi_tier integration/m2_atomic_multi_tier.py "integration;m2" 120)
llvmvm_add_py_test(m2_o0_into_o2_swap   integration/m2_o0_into_o2_swap.py   "integration;m2" 120)
llvmvm_add_py_test(m2_compile_and_swap  integration/m2_compile_and_swap.py  "integration;m2" 120)

# M3 Integration Gates
llvmvm_add_py_test(m3_exceptions                 integration/m3_exceptions.py                 "integration;m3" 120)
llvmvm_add_py_test(m3_tls_and_hotswap            integration/m3_tls_and_hotswap.py            "integration;m3" 120)
llvmvm_add_py_test(m3_dlopen_weak_sections       integration/m3_dlopen_weak_sections.py       "integration;m3" 120)
llvmvm_add_py_test(m3_zlib_isolation             integration/m3_zlib_isolation.py             "integration;m3" 120)
llvmvm_add_py_test(m3_multiprocess_fork_launcher integration/m3_multiprocess_fork_launcher.py "integration;m3" 120)
llvmvm_add_py_test(m3_gtest_ctor_prune           integration/m3_gtest_ctor_prune.py           "integration;m3" 120)
llvmvm_add_py_test(m3_test_zygote                integration/m3_test_zygote.py                "integration;m3" 120)
llvmvm_add_py_test(m3_subproc_zygote             integration/m3_subproc_zygote.py             "integration;m3" 120)
llvmvm_add_py_test(m3_zygote_hotswap             integration/m3_zygote_hotswap.py             "integration;m3" 120)
llvmvm_add_py_test(m3_descendant_learning        integration/m3_descendant_learning.py        "integration;m3" 120)
llvmvm_add_py_test(m3_demand_compile             integration/m3_demand_compile.py             "integration;m3" 120)
llvmvm_add_py_test(m3_overlapped_preload         integration/m3_overlapped_preload.py         "integration;m3" 120)
llvmvm_add_py_test(m3_overlay_and_warmset        integration/m3_overlay_and_warmset.py        "integration;m3" 120)
llvmvm_add_py_test(m3_checkpoint_and_launcher    integration/m3_checkpoint_and_launcher.py    "integration;m3" 120)
llvmvm_add_py_test(m3_jit_symbols                integration/m3_jit_symbols.py                "integration;m3" 120)
llvmvm_add_py_test(m3_hugepages                  integration/m3_hugepages.py                  "integration;m3" 120)

# M4 Chromium End-to-End Gates
llvmvm_add_py_test(m4_base_unittests            chrome/m4_base_unittests.py            "chrome;m4" 360)
llvmvm_add_py_test(m4_chrome_render_and_hotswap chrome/m4_chrome_render_and_hotswap.py "chrome;m4" 360)
llvmvm_add_py_test(m4_vertical_tabs_swap_bench  chrome/m4_vertical_tabs_swap_bench.py  "chrome;m4" 360)
