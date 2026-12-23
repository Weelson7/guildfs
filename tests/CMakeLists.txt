# doctest is single-header; SOURCE_SUBDIR points nowhere so its own CMakeLists is skipped.
FetchContent_Declare(doctest
  GIT_REPOSITORY https://github.com/doctest/doctest.git
  GIT_TAG v2.4.12
  GIT_SHALLOW TRUE
  SOURCE_SUBDIR none)
gfs_dependency(doctest)

# Cases only one OS can run, in files of their own: fork, sysfs, raw POSIX sockets, system calls
# failing on demand through the linker's --wrap.
set(GFS_TESTS_posix
  unit/common/test_assert_posix.cpp
  unit/file/test_file_posix.cpp
  unit/transport/test_tcp_direct_posix.cpp)
set(GFS_TESTS_windows "")

# Tests are composition roots too: they may name concrete implementations (Instructions §1).
add_executable(gfs_tests
  main.cpp
  support/smallest_guild.cpp
  support/${GFS_OS}/faults.cpp
  support/${GFS_OS}/os.cpp
  unit/common/test_clock.cpp
  unit/common/test_crypto.cpp
  unit/common/test_parallel.cpp
  unit/common/test_queues.cpp
  unit/common/test_result.cpp
  unit/common/test_types.cpp
  unit/file/test_file.cpp
  unit/wire/test_bytes.cpp
  unit/wire/test_unit_ref.cpp
  unit/identity/test_certificate.cpp
  unit/identity/test_delegation_chain.cpp
  unit/identity/test_delegation_property.cpp
  unit/identity/test_identity_file.cpp
  unit/charter/test_charter.cpp
  unit/guild/test_guild.cpp
  unit/manifest/test_manifest.cpp
  unit/manifest/test_version_vector.cpp
  unit/placement/test_gcrush.cpp
  unit/routing/test_por.cpp
  unit/sim/test_sim.cpp
  unit/storage/test_local_disk.cpp
  unit/transport/test_session.cpp
  unit/transport/test_tcp_direct.cpp
  unit/control/test_local_store.cpp
  unit/control/test_quorum_store.cpp
  unit/chunking/test_gear.cpp
  unit/engine/test_versions.cpp
  unit/engine/test_guild.cpp
  unit/liveness/test_swim.cpp
  unit/engine/test_node.cpp
  unit/engine/test_repair.cpp
  unit/repair/test_repair.cpp
  unit/engine/test_segment_io.cpp
  unit/cipher/test_aead.cpp
  unit/codec/test_lz4.cpp
  unit/discovery/test_rendezvous.cpp
  conformance/test_chunking.cpp
  conformance/test_identity.cpp
  conformance/test_liveness.cpp
  conformance/test_placement.cpp
  conformance/test_routing.cpp
  conformance/test_redundancy.cpp
  conformance/test_repair.cpp
  conformance/test_codec.cpp
  conformance/test_cipher.cpp
  conformance/test_storage.cpp
  conformance/test_transport.cpp
  conformance/test_write.cpp
  conformance/test_control.cpp
  conformance/test_discovery.cpp
  conformance/test_fetch.cpp
  unit/fetch/test_dynamic.cpp
  integration/test_smallest_guild.cpp
  integration/test_local_guild.cpp
  unit/app/test_backend.cpp
  unit/app/test_config.cpp
  unit/registry/test_registry.cpp
  unit/app/test_local.cpp
  ${GFS_TESTS_${GFS_OS}})
target_include_directories(gfs_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_include_directories(gfs_tests SYSTEM PRIVATE ${doctest_SOURCE_DIR})
# where the reference guildfs.ini is, which test_config.cpp reads
target_compile_definitions(gfs_tests PRIVATE GFS_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
target_link_libraries(gfs_tests PRIVATE
  gfs_app gfs_engine gfs_sim gfs_wire gfs_file gfs_control_api gfs_chunking_gear gfs_chunking_fixed
  gfs_liveness_swim gfs_liveness_heartbeat gfs_write_chain gfs_write_direct gfs_fetch_static gfs_fetch_dynamic gfs_repair_full gfs_repair_selective gfs_repair_standard
  gfs_identity_flat_acl gfs_identity_delegation_chain gfs_manifest gfs_charter gfs_placement_round_robin gfs_placement_gcrush gfs_routing_greedy_nearest gfs_routing_por
  gfs_redundancy_replication gfs_redundancy_erasure gfs_codec_raw gfs_codec_lz4 gfs_cipher_plain gfs_cipher_aead gfs_storage_in_memory gfs_storage_local_disk gfs_transport_in_process gfs_transport_tcp_direct
  gfs_control_local_store gfs_control_quorum_store gfs_discovery_static_address_book gfs_discovery_rendezvous
  gfs_warnings)
# The system calls of tests/support/faults.hpp, which fail on demand. The linker's own option:
# the code under test is not compiled differently. GNU ld only, so not on Windows. Under
# _FORTIFY_SOURCE (on by default with optimisation on Ubuntu) a poll on a span is __poll_chk.
if(GFS_OS STREQUAL posix)
  foreach(call poll __poll_chk send recv connect socket setsockopt bind listen fsync fstat write)
    target_link_options(gfs_tests PRIVATE "-Wl,--wrap=${call}")
  endforeach()
endif()
add_test(NAME gfs_tests COMMAND ${GFS_TEST_LAUNCHER} $<TARGET_FILE:gfs_tests>)
