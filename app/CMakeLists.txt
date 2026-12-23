# The composition root is the only target that links concrete implementations (Architecture §3).
get_property(GFS_IMPLEMENTATIONS GLOBAL PROPERTY GFS_IMPLEMENTATIONS)
# the local interface's frames alone, for a client of the backend that has no engine (the mount)
add_library(gfs_local STATIC local.cpp)
target_include_directories(gfs_local PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gfs_local PUBLIC gfs_net PRIVATE gfs_warnings)
target_compile_options(gfs_local PRIVATE -fno-exceptions)
add_library(gfs_app STATIC backend.cpp config.cpp setup.cpp text.cpp)
target_include_directories(gfs_app PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gfs_app
  PUBLIC gfs_local gfs_registry gfs_engine gfs_identity_delegation_chain gfs_charter gfs_guild
  PRIVATE gfs_warnings gfs_file gfs_net ${GFS_IMPLEMENTATIONS})
target_compile_options(gfs_app PRIVATE -fno-exceptions)
