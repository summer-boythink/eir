cmake_minimum_required(VERSION 3.20)
project(Eir LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Use llvm-config directly. Debian's LLVM CMake package references optional
# zstd targets that are not installed in this environment, while the shared
# libLLVM is self-contained.
find_program(LLVM_CONFIG NAMES llvm-config-18 llvm-config REQUIRED)
execute_process(COMMAND ${LLVM_CONFIG} --version
                OUTPUT_VARIABLE LLVM_PACKAGE_VERSION
                OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${LLVM_CONFIG} --includedir
                OUTPUT_VARIABLE LLVM_INCLUDE_DIR
                OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${LLVM_CONFIG} --libdir
                OUTPUT_VARIABLE LLVM_LIBRARY_DIR
                OUTPUT_STRIP_TRAILING_WHITESPACE)
execute_process(COMMAND ${LLVM_CONFIG} --link-shared --libs
                OUTPUT_VARIABLE LLVM_SHARED_LIBS
                OUTPUT_STRIP_TRAILING_WHITESPACE)
message(STATUS "Found LLVM ${LLVM_PACKAGE_VERSION} at ${LLVM_INCLUDE_DIR}")

add_compile_options(-fno-rtti -Wall -Wextra -Wno-unused-parameter)
include_directories(SYSTEM ${LLVM_INCLUDE_DIR})
link_directories(${LLVM_LIBRARY_DIR})

find_package(Threads REQUIRED)

# ---------------------------------------------------------------------------
# Runtime library: linked into every compiled Eir program.
# ---------------------------------------------------------------------------
add_library(eirrt STATIC runtime/runtime.cpp)
target_include_directories(eirrt PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/runtime)
target_link_libraries(eirrt PUBLIC Threads::Threads m)

# ---------------------------------------------------------------------------
# Compiler.
# ---------------------------------------------------------------------------
add_executable(eir
  src/main.cpp
  src/lexer.cpp
  src/parser.cpp
  src/codegen.cpp
)

target_include_directories(eir PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
# LLVM_SHARED_LIBS is "-lLLVM-18"; turn it into a link item.
separate_arguments(LLVM_SHARED_LIBS_LIST NATIVE_COMMAND "${LLVM_SHARED_LIBS}")
target_link_libraries(eir PRIVATE ${LLVM_SHARED_LIBS_LIST} Threads::Threads)
target_link_options(eir PRIVATE "-Wl,-rpath,${LLVM_LIBRARY_DIR}")

add_dependencies(eir eirrt)

# Paths baked into the compiler so `eir build` can link without flags.
target_compile_definitions(eir PRIVATE
  EIR_RUNTIME_LIB="$<TARGET_FILE:eirrt>"
  EIR_CXX="${CMAKE_CXX_COMPILER}"
  EIR_LLVM_VERSION="${LLVM_PACKAGE_VERSION}"
)

enable_testing()
add_executable(eir_hotswap_test tests/hotswap_test.cpp)
target_link_libraries(eir_hotswap_test PRIVATE eirrt)
add_test(NAME eir_hotswap COMMAND eir_hotswap_test)

add_test(NAME eir_smoke
         COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_tests.sh
                 $<TARGET_FILE:eir>
                 ${CMAKE_CURRENT_SOURCE_DIR}/examples)
