set(FUZZ_FLAGS -fsanitize=fuzzer,address,undefined)
# Clang 15's ASan cannot always place its shadow memory under the address randomisation of newer
# kernels (WSL 6.6): about a third of the runs died at start. Without randomisation every run starts.
find_program(SETARCH setarch)
set(FUZZ_LAUNCH "")
if(SETARCH)
  set(FUZZ_LAUNCH ${SETARCH} ${CMAKE_HOST_SYSTEM_PROCESSOR} -R)
endif()

# One target per decoder of network bytes (Instructions §6).
function(gfs_fuzz_target name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE ${ARGN} gfs_warnings)
  target_compile_options(${name} PRIVATE ${FUZZ_FLAGS})
  target_link_options(${name} PRIVATE ${FUZZ_FLAGS})
  add_test(NAME ${name}
    COMMAND ${GFS_TEST_LAUNCHER} ${FUZZ_LAUNCH} $<TARGET_FILE:${name}> -runs=20000 -max_len=65536)
endfunction()

gfs_fuzz_target(fuzz_unit_ref gfs_wire)
gfs_fuzz_target(fuzz_certificate_chain gfs_identity_delegation_chain)
target_include_directories(fuzz_certificate_chain PRIVATE ${PROJECT_SOURCE_DIR}/tests)
gfs_fuzz_target(fuzz_manifest gfs_manifest)
gfs_fuzz_target(fuzz_version_vector gfs_manifest)
gfs_fuzz_target(fuzz_session gfs_transport_tcp_direct)
gfs_fuzz_target(fuzz_records gfs_control_quorum_store gfs_identity_delegation_chain)
gfs_fuzz_target(fuzz_charter gfs_charter)
gfs_fuzz_target(fuzz_announcement gfs_discovery_rendezvous)
gfs_fuzz_target(fuzz_relay gfs_transport_tcp_direct)
gfs_fuzz_target(fuzz_chain_put gfs_engine)
gfs_fuzz_target(fuzz_pieces gfs_wire)
gfs_fuzz_target(fuzz_lz4 gfs_codec_lz4)
