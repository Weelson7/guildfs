cmake_minimum_required(VERSION 3.25)
project(guildfs VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(GFS_TESTS "Build unit, conformance and integration tests" ON)
option(GFS_FUZZ "Build libFuzzer targets (Clang only)" OFF)
option(GFS_COVERAGE "Instrument every target for gcov coverage (GCC)" OFF)
# Off in the submission tree (tools/submission.py), which holds only the implementations the
# defaults of guildfs.ini pick: the registry then builds no other, and invalid() refuses them.
option(GFS_BASELINES "Build every implementation, the baselines kept for comparison included" ON)
set(GFS_SANITIZE "" CACHE STRING "Value for -fsanitize=, e.g. address,undefined or thread")

add_library(gfs_warnings INTERFACE)
target_compile_options(gfs_warnings INTERFACE
  -Wall -Wextra -Wpedantic -Werror -Wconversion -Wshadow)

if(GFS_SANITIZE)
  add_compile_options(-fsanitize=${GFS_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${GFS_SANITIZE})
endif()

# Every library a fuzz target links gives libFuzzer coverage feedback, not only the harness; the
# fuzz preset also builds them under ASan and UBSan, so a bad access inside a decoder is caught.
if(GFS_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link)
endif()

# Counters are updated atomically: transport threads run the same code as the test thread, and
# racing increments would lose counts and report executed lines as unrun.
if(GFS_COVERAGE)
  add_compile_options(--coverage -O0 -fprofile-update=atomic)
  add_link_options(--coverage)
endif()

# Sanitizer runtimes before LLVM 18 crash at start-up under high kernel ASLR entropy
# (vm.mmap_rnd_bits > 28); running tests with ASLR disabled avoids needing root to lower it.
set(GFS_TEST_LAUNCHER "")
if((GFS_SANITIZE OR GFS_FUZZ) AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_program(SETARCH setarch REQUIRED)
  set(GFS_TEST_LAUNCHER ${SETARCH} ${CMAKE_SYSTEM_PROCESSOR} -R)
endif()

if(GFS_BASELINES)
  add_compile_definitions(GFS_BASELINES)
elseif(GFS_TESTS)
  message(FATAL_ERROR "the tests are written against the baselines: GFS_TESTS needs GFS_BASELINES")
endif()

include(cmake/deps.cmake)
gfs_add_libsodium()
# the lz4 codec's library, where the tree holds that codec (tools/submission.py may leave it out)
if(IS_DIRECTORY ${PROJECT_SOURCE_DIR}/core/codec/lz4)
  gfs_add_lz4()
endif()

# The OS whose implementations the build takes, where core/ and the tests have one per OS
# (Instructions §1): posix/ or windows/, chosen here, never by configuration.
if(WIN32)
  set(GFS_OS windows)
else()
  set(GFS_OS posix)
endif()

enable_testing()
add_subdirectory(core)
add_subdirectory(app)
# guildfsd: this machine's backend, which the guildfs command and the other clients talk to,
# and the FUSE mount, which is Linux only for now.
add_subdirectory(deploy/native)
if(GFS_TESTS)
  add_subdirectory(tests)
endif()
# the benchmarks; without the baselines (the submission) the routing simulator's alone
if(GFS_TESTS OR NOT GFS_BASELINES)
  add_subdirectory(bench)
endif()
if(GFS_FUZZ)
  add_subdirectory(fuzz)
endif()
