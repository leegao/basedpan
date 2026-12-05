cmake_minimum_required(VERSION 3.20)
project(panthor2kbase_v2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Python3 REQUIRED COMPONENTS Interpreter)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBDRM REQUIRED libdrm)

# Extract from predownloaded/mali_kbase_emu_prebuilt_x86_64.zip
set(KBASE_STUB_SO "third_party/prebuilts/mali_kbase_emu/libmali_kbase_emu_stub.so" CACHE FILEPATH "")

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

add_library(panthor2kbase_output_trace STATIC src/equiv/output_trace.cpp)
target_include_directories(panthor2kbase_output_trace PUBLIC include)
target_include_directories(panthor2kbase_output_trace PRIVATE ${LIBDRM_INCLUDE_DIRS})
target_compile_options(panthor2kbase_output_trace PRIVATE -Wall -Wextra)

add_library(panthor_emu SHARED src/panthor_emu/panthor_emu.cpp)
target_include_directories(panthor_emu PUBLIC include PRIVATE "${PANTHOR_UAPI_DIR}")
target_include_directories(panthor_emu PRIVATE ${LIBDRM_INCLUDE_DIRS})
target_link_libraries(panthor_emu PUBLIC panthor2kbase_output_trace)
target_compile_options(panthor_emu PRIVATE -Wall -Wextra)

add_library(panthor2kbase_adapter STATIC
  src/adapter/csf_normalizer.cpp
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

add_executable(test_differential_equiv tests/test_differential_equiv.cpp)
target_include_directories(test_differential_equiv PRIVATE
  include
  "${GEN_DIR}"
  "${PANTHOR_UAPI_DIR}"
  "${LIBDRM_INCLUDE_DIRS}"
  "${CMAKE_SOURCE_DIR}/include/bionic_runtime"
  "${CMAKE_SOURCE_DIR}/src/csf_emu"
)
target_link_libraries(test_differential_equiv PRIVATE
  panthor_emu
  panthor2kbase_adapter
  dl
)
target_compile_options(test_differential_equiv PRIVATE -Wall -Wextra)

enable_testing()
add_test(NAME differential_trace_gen
  COMMAND test_differential_equiv "${KBASE_STUB_SO}" "${CMAKE_BINARY_DIR}/traces"
)
