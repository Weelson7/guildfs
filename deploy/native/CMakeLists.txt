# guildfsd (deploy/native/guildfsd.cpp): the backend's main, glue over app/backend.hpp, so it is
# outside the module budgets and the coverage measure. Linked statically against libstdc++ so the
# binary built here runs on the course cluster's newer distribution; on Windows statically against
# everything MinGW brings (libstdc++, libgcc, winpthreads), so guildfsd.exe needs no DLL beside
# the system's.
add_executable(guildfsd guildfsd.cpp)
target_link_libraries(guildfsd PRIVATE gfs_app gfs_warnings)
if(GFS_OS STREQUAL windows)
  target_link_options(guildfsd PRIVATE -static)
else()
  target_link_options(guildfsd PRIVATE -static-libstdc++ -static-libgcc)
endif()

# guildfs_mount (guildfs_mount.cpp, S14): a FUSE mount of a guild, a client of the backend that
# links the local interface's frames and no engine, built only on Linux where libfuse 3 is found
# (pkg-config fuse3, the libfuse3-dev package). WinFsp's FUSE layer offers the same API on
# Windows, for a later version.
if(GFS_OS STREQUAL posix)
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(FUSE3 QUIET IMPORTED_TARGET fuse3)
  endif()
  if(FUSE3_FOUND)
    add_executable(guildfs_mount guildfs_mount.cpp)
    target_link_libraries(guildfs_mount PRIVATE gfs_local gfs_warnings PkgConfig::FUSE3)
    target_link_options(guildfs_mount PRIVATE -static-libstdc++ -static-libgcc)  # libfuse3 alone
  endif()
endif()
