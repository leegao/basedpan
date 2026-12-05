cmake_minimum_required(VERSION 3.20)
project(panthor2kbase_v2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBDRM REQUIRED libdrm)

set(KBASE_STUB_SO "${CMAKE_SOURCE_DIR}/third_party/prebuilts/mali_kbase_emu/libmali_kbase_emu_stub.so" CACHE FILEPATH "")
set(PANFROST_ICD_JSON "${CMAKE_SOURCE_DIR}/third_party/prebuilts/vulkan_panfrost/headless/panfrost_devenv_icd.x86_64.json" CACHE FILEPATH "")

set(GEN_DIR "${CMAKE_BINARY_DIR}/generated")
set(GEN_HPP "${GEN_DIR}/panthor2kbase_spec_gen.hpp")
set(GEN_CPP "${GEN_DIR}/panthor2kbase_spec_gen.cpp")
set(PANTHOR_UAPI_DIR "${CMAKE_SOURCE_DIR}/include/uapi/drm")

add_custom_command(
  OUTPUT "${GEN_HPP}" "${GEN_CPP}"
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/spec/codegen_cpp.py" --out-dir "${GEN_DIR}"
  DEPENDS
    "${CMAKE_SOURCE_DIR}/spec/kbase_versions.py"
    "${CMAKE_SOURCE_DIR}/spec/panthor_uapi.py"
    "${CMAKE_SOURCE_DIR}/spec/kbase_uapi.py"
    "${CMAKE_SOURCE_DIR}/spec/semantics_dsl.py"
    "${CMAKE_SOURCE_DIR}/spec/codegen_cpp.py"
  COMMENT "Extracting C++20 operational translator from spec/semantics_dsl.py"
)

add_library(panthor2kbase_output_trace STATIC
  src/equiv/output_trace.cpp
  src/equiv/valhall_desc.cpp
)
target_include_directories(panthor2kbase_output_trace PUBLIC include)
target_include_directories(panthor2kbase_output_trace PRIVATE
  ${LIBDRM_INCLUDE_DIRS}
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
)
target_compile_options(panthor2kbase_output_trace PRIVATE -Wall -Wextra)

add_library(panthor_emu SHARED
  src/panthor_emu/panthor_emu.cpp
  src/csf_emu/lifted_csffw.c
)
target_include_directories(panthor_emu PUBLIC include PRIVATE
  "${PANTHOR_UAPI_DIR}"
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
  ${LIBDRM_INCLUDE_DIRS}
)
target_link_libraries(panthor_emu PUBLIC panthor2kbase_output_trace pthread)
target_compile_options(panthor_emu PRIVATE -Wall -Wextra)

add_library(panthor2kbase_adapter STATIC
  src/adapter/csf_normalizer.cpp
  src/adapter/va_mapper.cpp
  src/adapter/vm_manager.cpp
  src/adapter/bo_manager.cpp
  src/adapter/syncobj_scheduler.cpp
  src/adapter/csg_manager.cpp
  src/adapter/panthor_adapter.cpp
  "${GEN_CPP}"
)
target_include_directories(panthor2kbase_adapter PUBLIC
  include
  "${GEN_DIR}"
  PRIVATE
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
)
target_link_libraries(panthor2kbase_adapter PUBLIC panthor2kbase_output_trace)
target_compile_options(panthor2kbase_adapter PRIVATE -Wall -Wextra)

add_library(panthor_preload SHARED src/preload/panthor_preload.cpp)
target_include_directories(panthor_preload PRIVATE
  include
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
)
target_link_libraries(panthor_preload PRIVATE panthor_emu panthor2kbase_adapter dl)
target_compile_options(panthor_preload PRIVATE -Wall -Wextra)

add_executable(test_differential_equiv tests/test_differential_equiv.cpp)
target_include_directories(test_differential_equiv PRIVATE
  include
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
)
target_link_libraries(test_differential_equiv PRIVATE panthor_emu panthor2kbase_adapter dl)
target_compile_options(test_differential_equiv PRIVATE -Wall -Wextra)

add_executable(test_panthor_emu_m2 tests/test_panthor_emu_m2.cpp)
target_include_directories(test_panthor_emu_m2 PRIVATE
  include
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
)
target_link_libraries(test_panthor_emu_m2 PRIVATE panthor_emu)
target_compile_options(test_panthor_emu_m2 PRIVATE -Wall -Wextra)

find_library(VULKAN_LIB NAMES vulkan libvulkan.so.1)
find_path(VULKAN_INCLUDE_DIR vulkan/vulkan.h
  HINTS
    "$ENV{VULKAN_HEADERS_INCLUDE_DIR}"
    "/working_dir/c_10e3f35568c59d8e/build_env/tools/vulkan-headers/include"
    "/usr/include"
)

enable_testing()
add_test(NAME differential_trace_gen
  COMMAND test_differential_equiv "${KBASE_STUB_SO}" "${CMAKE_BINARY_DIR}/traces"
)
add_test(NAME panthor_emu_m2
  COMMAND test_panthor_emu_m2
)

if(VULKAN_LIB AND VULKAN_INCLUDE_DIR)
  add_executable(test_panvk_zero_overlay tests/test_panvk_zero_overlay.cpp)
  target_include_directories(test_panvk_zero_overlay PRIVATE "${VULKAN_INCLUDE_DIR}")
  target_link_libraries(test_panvk_zero_overlay PRIVATE "${VULKAN_LIB}")
  target_compile_options(test_panvk_zero_overlay PRIVATE -Wall -Wextra)

  add_test(NAME panvk_zero_overlay_path1_panthor_emu
    COMMAND test_panvk_zero_overlay
  )
  set_tests_properties(panvk_zero_overlay_path1_panthor_emu PROPERTIES
    ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=panthor_emu;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
  )

  add_test(NAME panvk_zero_overlay_path2_kbase_adapter
    COMMAND test_panvk_zero_overlay
  )
  set_tests_properties(panvk_zero_overlay_path2_kbase_adapter PROPERTIES
    ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=kbase_adapter;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;PANTHOR_KBASE_STUB_SO=${KBASE_STUB_SO};PANTHOR_KBASE_PROFILE=husky_r54p1_v1_38;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
  )

  # M3: Real unmodified libvulkan_panfrost.so compute dispatch + Z3 equivalence
  add_executable(test_panvk_compute_equiv tests/test_panvk_compute_equiv.cpp)
  target_include_directories(test_panvk_compute_equiv PRIVATE "${VULKAN_INCLUDE_DIR}")
  target_link_libraries(test_panvk_compute_equiv PRIVATE "${VULKAN_LIB}")
  target_compile_options(test_panvk_compute_equiv PRIVATE -Wall -Wextra)

  add_test(NAME panvk_compute_path1_panthor_emu COMMAND test_panvk_compute_equiv)
  set_tests_properties(panvk_compute_path1_panthor_emu PROPERTIES
    ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=panthor_emu;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;PANTHOR_TRACE_OUT=${CMAKE_BINARY_DIR}/traces/panvk_compute_panthor.jsonl;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
  )

  foreach(PROF mt6878_r44p1_v1_21 gs201_r47p0_v1_24 husky_r54p1_v1_38)
    add_test(NAME panvk_compute_path2_${PROF} COMMAND test_panvk_compute_equiv)
    set_tests_properties(panvk_compute_path2_${PROF} PROPERTIES
      ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=kbase_adapter;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;PANTHOR_KBASE_STUB_SO=${KBASE_STUB_SO};PANTHOR_KBASE_PROFILE=${PROF};PANTHOR_TRACE_OUT=${CMAKE_BINARY_DIR}/traces/panvk_compute_kbase_${PROF}.jsonl;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
    )
    add_test(NAME z3_panvk_compute_${PROF}
      COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/check_equiv.py"
        --panthor-trace "${CMAKE_BINARY_DIR}/traces/panvk_compute_panthor.jsonl"
        --kbase-trace "${CMAKE_BINARY_DIR}/traces/panvk_compute_kbase_${PROF}.jsonl"
    )
    set_tests_properties(z3_panvk_compute_${PROF} PROPERTIES
      DEPENDS "panvk_compute_path1_panthor_emu;panvk_compute_path2_${PROF}"
    )
  endforeach()

  # M4: Real unmodified libvulkan_panfrost.so offscreen triangle render (RUN_IDVS + RUN_FRAGMENT) + Z3 equivalence
  add_executable(test_panvk_graphics_equiv tests/test_panvk_graphics_equiv.cpp)
  target_include_directories(test_panvk_graphics_equiv PRIVATE "${VULKAN_INCLUDE_DIR}")
  target_link_libraries(test_panvk_graphics_equiv PRIVATE "${VULKAN_LIB}")
  target_compile_options(test_panvk_graphics_equiv PRIVATE -Wall -Wextra)

  add_test(NAME panvk_graphics_path1_panthor_emu COMMAND test_panvk_graphics_equiv)
  set_tests_properties(panvk_graphics_path1_panthor_emu PROPERTIES
    ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=panthor_emu;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;PANTHOR_TRACE_OUT=${CMAKE_BINARY_DIR}/traces/panvk_graphics_panthor.jsonl;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
  )

  foreach(PROF mt6878_r44p1_v1_21 gs201_r47p0_v1_24 husky_r54p1_v1_38)
    add_test(NAME panvk_graphics_path2_${PROF} COMMAND test_panvk_graphics_equiv)
    set_tests_properties(panvk_graphics_path2_${PROF} PROPERTIES
      ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=kbase_adapter;PAN_I_WANT_A_BROKEN_VULKAN_DRIVER=1;PANTHOR_KBASE_STUB_SO=${KBASE_STUB_SO};PANTHOR_KBASE_PROFILE=${PROF};PANTHOR_TRACE_OUT=${CMAKE_BINARY_DIR}/traces/panvk_graphics_kbase_${PROF}.jsonl;VK_ICD_FILENAMES=${PANFROST_ICD_JSON}"
    )
    add_test(NAME z3_panvk_graphics_${PROF}
      COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/check_equiv.py"
        --panthor-trace "${CMAKE_BINARY_DIR}/traces/panvk_graphics_panthor.jsonl"
        --kbase-trace "${CMAKE_BINARY_DIR}/traces/panvk_graphics_kbase_${PROF}.jsonl"
    )
    set_tests_properties(z3_panvk_graphics_${PROF} PROPERTIES
      DEPENDS "panvk_graphics_path1_panthor_emu;panvk_graphics_path2_${PROF}"
    )
  endforeach()
endif()

foreach(PROF mt6878_r44p1_v1_21 gs201_r47p0_v1_24 husky_r54p1_v1_38)
  add_test(NAME z3_equiv_${PROF}
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/check_equiv.py"
      --panthor-trace "${CMAKE_BINARY_DIR}/traces/trace_panthor.jsonl"
      --kbase-trace "${CMAKE_BINARY_DIR}/traces/trace_kbase_${PROF}.jsonl"
  )
  set_tests_properties(z3_equiv_${PROF} PROPERTIES
    DEPENDS differential_trace_gen
  )
endforeach()

add_executable(test_audit_remediations tests/test_audit_remediations.cpp)
target_include_directories(test_audit_remediations PRIVATE
  "${CMAKE_SOURCE_DIR}/include"
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
)
target_link_libraries(test_audit_remediations PRIVATE panthor_emu panthor2kbase_adapter dl)
target_compile_options(test_audit_remediations PRIVATE -Wall -Wextra)
add_test(NAME audit_remediations_g01_g25
  COMMAND test_audit_remediations "${KBASE_STUB_SO}"
)

add_executable(test_abi_parity_and_stress tests/test_abi_parity_and_stress.cpp)
target_include_directories(test_abi_parity_and_stress PRIVATE
  "${CMAKE_SOURCE_DIR}/include"
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
)
target_link_libraries(test_abi_parity_and_stress PRIVATE panthor_emu panthor2kbase_adapter dl pthread)
target_compile_options(test_abi_parity_and_stress PRIVATE -Wall -Wextra)
add_test(NAME abi_parity_and_mt_stress
  COMMAND test_abi_parity_and_stress "${KBASE_STUB_SO}"
)

# M5.5 Pre-Silicon Hardening (V3-01..V3-13): strict Husky spy + panthor_emu + preload + spec parity
add_executable(test_m55_pre_silicon tests/test_m55_pre_silicon.cpp)
target_include_directories(test_m55_pre_silicon PRIVATE
  "${CMAKE_SOURCE_DIR}/include"
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
  "${CMAKE_SOURCE_DIR}/include/mali_kbase_abi"
)
target_link_libraries(test_m55_pre_silicon PRIVATE panthor_emu panthor2kbase_adapter dl pthread)
target_compile_options(test_m55_pre_silicon PRIVATE -Wall -Wextra)

add_test(NAME m55_pre_silicon_hardening
  COMMAND test_m55_pre_silicon "${KBASE_STUB_SO}"
)
add_test(NAME m55_preload_syscalls_path1_panthor_emu
  COMMAND test_m55_pre_silicon --preload-syscalls
)
set_tests_properties(m55_preload_syscalls_path1_panthor_emu PROPERTIES
  ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=panthor_emu"
)
add_test(NAME m55_preload_syscalls_path2_kbase_adapter
  COMMAND test_m55_pre_silicon --preload-syscalls
)
set_tests_properties(m55_preload_syscalls_path2_kbase_adapter PROPERTIES
  ENVIRONMENT "LD_PRELOAD=$<TARGET_FILE:panthor_preload>;PANTHOR_PRELOAD_MODE=kbase_adapter;PANTHOR_KBASE_STUB_SO=${KBASE_STUB_SO};PANTHOR_KBASE_PROFILE=husky_r54p1_v1_38"
)
add_test(NAME m55_spec_header_abi_parity
  COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tests/test_spec_header_parity.py" $<TARGET_FILE:test_m55_pre_silicon>
)
