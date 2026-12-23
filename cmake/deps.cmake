# Where fetched dependencies come from. For a dependency <name>, the first existing directory
# among $GFS_DEPS_DIR/<name> and third_party/deps/<name> (tools/install_third_party.sh) is used
# instead of the network, so builds work offline: on the course cluster, or where GitHub is
# unreachable. CI has neither and fetches.
include(FetchContent)
include(ExternalProject)
enable_language(C)

macro(gfs_dependency name)
  string(TOUPPER ${name} gfs_upper)
  set(gfs_candidates ${PROJECT_SOURCE_DIR}/third_party/deps/${name})
  if(DEFINED ENV{GFS_DEPS_DIR})
    list(PREPEND gfs_candidates $ENV{GFS_DEPS_DIR}/${name})
  endif()
  foreach(gfs_dir IN LISTS gfs_candidates)
    if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_${gfs_upper} AND IS_DIRECTORY ${gfs_dir})
      set(FETCHCONTENT_SOURCE_DIR_${gfs_upper} ${gfs_dir})
    endif()
  endforeach()
  FetchContent_MakeAvailable(${name})
endmacro()

# libsodium (Architecture §6): the pinned release, built as a static library by its own configure
# script, out of the source tree, and exposed as the imported target `sodium`.
function(gfs_add_libsodium)
  FetchContent_Declare(libsodium
    URL https://github.com/jedisct1/libsodium/releases/download/1.0.20-RELEASE/libsodium-1.0.20.tar.gz
    URL_HASH SHA256=ebb65ef6ca439333c2bb41a0c1990587288da07f6c7fd07cb3a18cc18d30ce19
    SOURCE_SUBDIR none)
  gfs_dependency(libsodium)
  if(WIN32)
    gfs_compile_libsodium()
    return()
  endif()
  set(prefix ${CMAKE_BINARY_DIR}/libsodium)
  set(library ${prefix}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}sodium${CMAKE_STATIC_LIBRARY_SUFFIX})
  ExternalProject_Add(libsodium_build
    SOURCE_DIR ${libsodium_SOURCE_DIR}
    BINARY_DIR ${prefix}/build
    INSTALL_DIR ${prefix}
    CONFIGURE_COMMAND ${libsodium_SOURCE_DIR}/configure --prefix=<INSTALL_DIR> --disable-shared
                      --enable-static --with-pic --disable-dependency-tracking
    BUILD_BYPRODUCTS ${library})
  file(MAKE_DIRECTORY ${prefix}/include)
  add_library(sodium STATIC IMPORTED GLOBAL)
  set_target_properties(sodium PROPERTIES
    IMPORTED_LOCATION ${library}
    INTERFACE_INCLUDE_DIRECTORIES ${prefix}/include)
  add_dependencies(sodium libsodium_build)
endfunction()

# On Windows the configure script needs a POSIX shell and make, so the same release is compiled
# here from its C sources, the way its own build.zig does: the portable code only, no assembly,
# and the version header its MSVC build ships. Random bytes come from RtlGenRandom (advapi32).
function(gfs_compile_libsodium)
  set(src ${libsodium_SOURCE_DIR}/src/libsodium)
  set(include ${CMAKE_BINARY_DIR}/libsodium/include)
  file(GLOB_RECURSE sources ${src}/*.c)
  file(COPY ${src}/include/sodium.h ${src}/include/sodium DESTINATION ${include})
  file(COPY ${libsodium_SOURCE_DIR}/builds/msvc/version.h DESTINATION ${include}/sodium)
  add_library(sodium STATIC ${sources})
  target_include_directories(sodium PUBLIC ${include} PRIVATE ${include}/sodium)
  target_compile_definitions(sodium
    PUBLIC SODIUM_STATIC=1
    PRIVATE CONFIGURED=1 NATIVE_LITTLE_ENDIAN=1 HAVE_STDINT_H=1 HAVE_INTTYPES_H=1 HAVE_TI_MODE=1
            HAVE_RAISE=1 HAVE_SYS_PARAM_H=1)
  target_compile_options(sodium PRIVATE -w -fno-strict-aliasing -fno-strict-overflow -fwrapv)
  target_link_libraries(sodium PUBLIC advapi32)
endfunction()

# LZ4 (Collet), the pinned release: its block format alone, lib/lz4.c compiled here as a static C
# library, so MinGW builds it the same way
function(gfs_add_lz4)
  FetchContent_Declare(lz4
    URL https://github.com/lz4/lz4/releases/download/v1.10.0/lz4-1.10.0.tar.gz
    URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
    SOURCE_SUBDIR none)
  gfs_dependency(lz4)
  add_library(lz4 STATIC ${lz4_SOURCE_DIR}/lib/lz4.c)
  target_include_directories(lz4 SYSTEM PUBLIC ${lz4_SOURCE_DIR}/lib)
endfunction()
