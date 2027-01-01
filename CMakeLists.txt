cmake_minimum_required(VERSION 3.20)
project(alder VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

# ---- LLVM ----
# Homebrew installs LLVM keg-only; point CMake at it unless the caller already did.
if(NOT LLVM_DIR AND EXISTS "/opt/homebrew/opt/llvm/lib/cmake/llvm")
  set(LLVM_DIR "/opt/homebrew/opt/llvm/lib/cmake/llvm")
endif()
# LLVM's package config only accepts exact versions, so check the major version by hand.
find_package(LLVM REQUIRED CONFIG)
if(NOT LLVM_VERSION_MAJOR EQUAL 23)
  message(FATAL_ERROR "Alder needs LLVM 23, found ${LLVM_PACKAGE_VERSION} at ${LLVM_DIR}")
endif()
message(STATUS "Using LLVM ${LLVM_PACKAGE_VERSION} from ${LLVM_DIR}")

separate_arguments(LLVM_DEFINITIONS_LIST NATIVE_COMMAND ${LLVM_DEFINITIONS})

# ---- Compiler core library ----
add_library(alder_core STATIC
  src/basic/Diagnostic.cpp
  src/basic/SourceManager.cpp
  src/basic/Version.cpp
  src/lex/Lexer.cpp
  src/lex/Token.cpp
  src/parse/AST.cpp
  src/parse/ASTPrinter.cpp
  src/parse/Parser.cpp
  src/sema/Clone.cpp
  src/sema/ConstEval.cpp
  src/sema/Regions.cpp
  src/sema/Modules.cpp
  src/sema/Prelude.cpp
  ${CMAKE_BINARY_DIR}/generated/EmbeddedStd.cpp
  src/sema/Resolver.cpp
  src/sema/Type.cpp
  src/sema/TypeChecker.cpp
  src/sema/TypeCheckerExpr.cpp
  src/sema/TypeCheckerGenerics.cpp
  src/sema/TypeCheckerMaps.cpp
  src/sema/TypeCheckerClasses.cpp
  src/sema/TypeCheckerErrors.cpp
  src/sema/TypeDumper.cpp
  src/codegen/IRGen.cpp
  src/codegen/IRGenExpr.cpp
  src/codegen/IRGenHeap.cpp
  src/codegen/IRGenMaps.cpp
  src/codegen/IRGenClasses.cpp
  src/codegen/IRGenCycles.cpp
    src/codegen/IRGenOptionals.cpp
    src/codegen/IRGenErrors.cpp
    src/codegen/IRGenStructs.cpp
    src/codegen/IRGenThreads.cpp
    src/codegen/IRGenDebug.cpp
    src/codegen/IRGenUnsafe.cpp
  src/codegen/IRGenFormat.cpp
  src/codegen/IRGenRefCount.cpp
  src/codegen/Backend.cpp
)
# The standard library (std/*.adr), built into the compiler.
file(GLOB_RECURSE ALDER_STD_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/std/*.adr)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/generated/EmbeddedStd.cpp
  COMMAND ${CMAKE_COMMAND} -DSTD_DIR=${CMAKE_SOURCE_DIR}/std -DOUT=${CMAKE_BINARY_DIR}/generated/EmbeddedStd.cpp
          -P ${CMAKE_SOURCE_DIR}/cmake/EmbedStd.cmake
  DEPENDS ${ALDER_STD_FILES} ${CMAKE_SOURCE_DIR}/cmake/EmbedStd.cmake
  COMMENT "Embedding the standard library")
target_include_directories(alder_core PUBLIC src ${LLVM_INCLUDE_DIRS})
target_compile_definitions(alder_core PUBLIC ${LLVM_DEFINITIONS_LIST})
target_compile_definitions(alder_core PUBLIC ALDER_VERSION="${PROJECT_VERSION}")
if(LLVM_LINK_LLVM_DYLIB)
  target_link_libraries(alder_core PUBLIC LLVM)
else()
  llvm_map_components_to_libnames(ALDER_LLVM_LIBS support core transformutils passes target native instrumentation
    irreader linker)
  target_link_libraries(alder_core PUBLIC ${ALDER_LLVM_LIBS})
endif()
target_compile_options(alder_core PUBLIC -Wall -Wextra -Wno-unused-parameter)

# ---- Runtime library (linked into every compiled Alder program) ----
set(ALDER_RT_SOURCES runtime/core.c runtime/gc.c runtime/map.c runtime/object.c runtime/perftime.c runtime/errors.c
    runtime/pool.c runtime/raw.c runtime/region.c runtime/thread.c runtime/trace.c)
add_library(alder_rt STATIC ${ALDER_RT_SOURCES})
set_target_properties(alder_rt PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(alder_rt PRIVATE -O2 -Wall -Wextra)
# The same, built with ThreadSanitizer, for `alderc --sanitize=thread`: the runtime's own
# atomics (the object locks) are then visible to it.
add_library(alder_rt_tsan STATIC ${ALDER_RT_SOURCES})
set_target_properties(alder_rt_tsan PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(alder_rt_tsan PRIVATE -O1 -g -fsanitize=thread -Wall -Wextra)
target_compile_definitions(alder_rt_tsan PRIVATE ALDER_NO_POOL) # TSan must see each allocation
# The same again as LLVM bitcode, built by LLVM's own clang so this LLVM can read it. An
# optimised build links it in before optimising, so small runtime functions (string
# comparison, indexing, ...) can be inlined into the program; the library above is still
# linked for the rest. (Backend::linkRuntimeBitcode)
find_program(ALDER_CLANG clang PATHS ${LLVM_TOOLS_BINARY_DIR} NO_DEFAULT_PATH REQUIRED)
find_program(ALDER_LLVM_LINK llvm-link PATHS ${LLVM_TOOLS_BINARY_DIR} NO_DEFAULT_PATH REQUIRED)
set(ALDER_RT_BITCODE_PARTS)
foreach(src ${ALDER_RT_SOURCES})
  get_filename_component(part ${src} NAME_WE)
  set(bc ${CMAKE_BINARY_DIR}/rt-bc/${part}.bc)
  add_custom_command(OUTPUT ${bc}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/rt-bc
    COMMAND ${ALDER_CLANG} -std=c11 -O2 -emit-llvm -c ${CMAKE_SOURCE_DIR}/${src} -o ${bc}
    DEPENDS ${src} runtime/alder_rt.h runtime/internal.h
    COMMENT "Compiling ${src} to bitcode")
  list(APPEND ALDER_RT_BITCODE_PARTS ${bc})
endforeach()
set(ALDER_RT_BITCODE ${CMAKE_BINARY_DIR}/alder_rt.bc)
add_custom_command(OUTPUT ${ALDER_RT_BITCODE}
  COMMAND ${ALDER_LLVM_LINK} ${ALDER_RT_BITCODE_PARTS} -o ${ALDER_RT_BITCODE}
  DEPENDS ${ALDER_RT_BITCODE_PARTS}
  COMMENT "Linking the runtime's bitcode")
add_custom_target(alder_rt_bitcode DEPENDS ${ALDER_RT_BITCODE})

# ---- Compiler executable ----
add_executable(alderc src/driver/main.cpp)
target_link_libraries(alderc PRIVATE alder_core)
add_dependencies(alderc alder_rt alder_rt_tsan alder_rt_bitcode)
# Where alderc finds the runtime when linking (overridable with ALDER_RUNTIME at run time).
target_compile_definitions(alderc PRIVATE ALDER_RUNTIME_LIB="$<TARGET_FILE:alder_rt>"
                                          ALDER_RUNTIME_TSAN_LIB="$<TARGET_FILE:alder_rt_tsan>" ALDER_LLVM_BIN_DIR="${LLVM_TOOLS_BINARY_DIR}"
                                          ALDER_STD_DIR="${CMAKE_SOURCE_DIR}/std"
                                          ALDER_RUNTIME_BITCODE="${ALDER_RT_BITCODE}")

# ---- Unit tests (GoogleTest) ----
include(FetchContent)
FetchContent_Declare(
  googletest
  GIT_REPOSITORY https://github.com/google/googletest.git
  GIT_TAG v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

enable_testing()
add_executable(alder_unit_tests
  tests/unit/DiagnosticTest.cpp
  tests/unit/GcTest.cpp
  tests/unit/LexerTest.cpp
  tests/unit/ParserTest.cpp
  tests/unit/ResolverTest.cpp
  tests/unit/SourceManagerTest.cpp
  tests/unit/TypeCheckerTest.cpp
  tests/unit/VersionTest.cpp
)
target_link_libraries(alder_unit_tests PRIVATE alder_core alder_rt GTest::gtest_main)
target_include_directories(alder_unit_tests PRIVATE runtime)
include(GoogleTest)
gtest_discover_tests(alder_unit_tests)

# ---- Runtime tests (C) ----
# The map runtime's hash table and B-tree against a reference, checking the B-tree's invariants.
add_executable(map_stress tests/runtime/map_stress.c)
set_target_properties(map_stress PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_include_directories(map_stress PRIVATE runtime)
target_compile_options(map_stress PRIVATE -O1 -Wall -Wextra)
target_link_libraries(map_stress PRIVATE alder_rt)
add_test(NAME runtime-map-stress COMMAND map_stress)

# ---- Golden tests (lit + FileCheck) ----
find_program(LIT_EXECUTABLE NAMES lit llvm-lit)
find_program(FILECHECK_EXECUTABLE NAMES FileCheck HINTS ${LLVM_TOOLS_BINARY_DIR})
find_program(SPLIT_FILE_EXECUTABLE NAMES split-file HINTS ${LLVM_TOOLS_BINARY_DIR})
if(LIT_EXECUTABLE AND FILECHECK_EXECUTABLE AND SPLIT_FILE_EXECUTABLE)
  add_test(NAME lit
    COMMAND ${LIT_EXECUTABLE} -sv ${CMAKE_SOURCE_DIR}/tests/lit
      --param alderc=$<TARGET_FILE:alderc>
      --param filecheck=${FILECHECK_EXECUTABLE}
      --param split-file=${SPLIT_FILE_EXECUTABLE})
  # The same tests with every program built under AddressSanitizer, to catch memory errors
  # in generated code (a count released too often, an element read after its list is freed).
  add_test(NAME lit-asan
    COMMAND ${LIT_EXECUTABLE} -sv ${CMAKE_SOURCE_DIR}/tests/lit
      --param alderc=$<TARGET_FILE:alderc>
      --param filecheck=${FILECHECK_EXECUTABLE}
      --param split-file=${SPLIT_FILE_EXECUTABLE}
      --param sanitize=address)
  # The run tests again at -O2: optimised programs must behave the same (plan.md §24).
  add_test(NAME lit-O2
    COMMAND ${LIT_EXECUTABLE} -sv ${CMAKE_SOURCE_DIR}/tests/lit/run
      --param alderc=$<TARGET_FILE:alderc>
      --param filecheck=${FILECHECK_EXECUTABLE}
      --param split-file=${SPLIT_FILE_EXECUTABLE}
      --param opt=2)
  # The thread tests under ThreadSanitizer, to catch data races in generated code.
  add_test(NAME lit-tsan
    COMMAND ${LIT_EXECUTABLE} -sv ${CMAKE_SOURCE_DIR}/tests/lit/run/threads
      --param alderc=$<TARGET_FILE:alderc>
      --param filecheck=${FILECHECK_EXECUTABLE}
      --param split-file=${SPLIT_FILE_EXECUTABLE}
      --param sanitize=thread)
  # They write test outputs to the same Output/ folders, so they must not run at once.
  set_tests_properties(lit lit-asan lit-tsan PROPERTIES RESOURCE_LOCK lit-output)
else()
  message(WARNING "lit, FileCheck or split-file not found: golden tests disabled (pip install lit)")
endif()
