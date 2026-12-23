# Module graph (Architecture §3, Instructions §1). Each pluggable interface is an INTERFACE
# target gfs_<module>_api; each implementation is its own library gfs_<module>_<impl> that links
# only its interface and what lies below every module (common, wire, manifest, file, net): a
# module never uses another, and gfs_implementation refuses any other target. Fixed modules
# (engine) link interfaces, never implementations, so a hidden dependency on a concrete class
# fails at link time as well as in tools/lint_includes.py.
# USES are public dependencies (their headers are included by ours); DEPS are private.
function(gfs_library name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "" "SOURCES;DEPS;USES")
  add_library(gfs_${name} STATIC ${arg_SOURCES})
  target_include_directories(gfs_${name} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(gfs_${name} PRIVATE gfs_warnings ${arg_DEPS} PUBLIC ${arg_USES})
  # Instructions §3: errors are Result<T>, never exceptions.
  target_compile_options(gfs_${name} PRIVATE -fno-exceptions)
endfunction()

function(gfs_interface module)
  add_library(gfs_${module}_api INTERFACE)
  target_link_libraries(gfs_${module}_api INTERFACE gfs_common)
endfunction()

# Without GFS_BASELINES an implementation the tree does not hold is skipped; the ones built are
# listed in the global property GFS_IMPLEMENTATIONS, which the registry and app/ link.
function(gfs_implementation module impl)
  if(NOT GFS_BASELINES AND NOT IS_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/${module}/${impl})
    return()
  endif()
  set_property(GLOBAL APPEND PROPERTY GFS_IMPLEMENTATIONS gfs_${module}_${impl})
  cmake_parse_arguments(PARSE_ARGV 2 arg "" "" "SOURCES;DEPS;USES")
  foreach(dep IN LISTS arg_DEPS arg_USES)
    if(dep MATCHES "^gfs_" AND NOT dep MATCHES "^gfs_(common|wire|manifest|file|net)$")
      message(FATAL_ERROR "gfs_${module}_${impl} links ${dep}: a module never uses another")
    endif()
  endforeach()
  gfs_library(${module}_${impl} ${ARGN} USES gfs_${module}_api)
endfunction()

gfs_library(common SOURCES common/assert.cpp common/clock.cpp common/crypto.cpp DEPS sodium)

# OS modules (Instructions §1): what each OS does its own way, behind an api.hpp, with the
# implementation for GFS_OS (posix/ or windows/, set by the top CMakeLists.txt). Winsock is a
# library of its own.
set(GFS_NET_LIBS_posix "")
set(GFS_NET_LIBS_windows ws2_32)
gfs_library(file SOURCES file/${GFS_OS}/file.cpp USES gfs_common)
gfs_library(net SOURCES net/${GFS_OS}/net.cpp USES gfs_common DEPS ${GFS_NET_LIBS_${GFS_OS}})
gfs_library(wire SOURCES wire/bytes.cpp wire/unit_ref.cpp USES gfs_common)
gfs_library(manifest SOURCES manifest/manifest.cpp manifest/version_vector.cpp USES gfs_common
  DEPS gfs_wire)
# the guild's charter: a shared format, like the manifest
gfs_library(charter SOURCES charter/charter.cpp USES gfs_common DEPS gfs_wire)
# the description of a guild and a machine the engine runs from, which app/ reads from text
gfs_library(guild SOURCES guild/guild.cpp USES gfs_common gfs_charter DEPS gfs_wire)

gfs_interface(chunking)
gfs_implementation(chunking gear SOURCES chunking/gear/gear.cpp)
gfs_implementation(chunking fixed SOURCES chunking/fixed/fixed.cpp)

gfs_interface(liveness)
gfs_implementation(liveness swim SOURCES liveness/swim/swim.cpp DEPS gfs_wire)
gfs_implementation(liveness heartbeat SOURCES liveness/heartbeat/heartbeat.cpp)

gfs_interface(write)
gfs_implementation(write chain SOURCES write/chain/chain.cpp)
gfs_implementation(write direct SOURCES write/direct/direct.cpp)

gfs_interface(fetch)
gfs_implementation(fetch static SOURCES fetch/static/static.cpp)
gfs_implementation(fetch dynamic SOURCES fetch/dynamic/dynamic.cpp)

gfs_interface(repair)
# the repair hands its own functions manifests, a shared format
target_link_libraries(gfs_repair_api INTERFACE gfs_manifest)
gfs_implementation(repair full SOURCES repair/full/full.cpp)
gfs_implementation(repair selective SOURCES repair/selective/selective.cpp)
gfs_implementation(repair standard SOURCES repair/standard/standard.cpp DEPS gfs_wire)

gfs_interface(identity)
gfs_implementation(identity flat_acl SOURCES identity/flat_acl/flat_acl.cpp)
gfs_implementation(identity delegation_chain
  SOURCES identity/delegation_chain/certificate.cpp identity/delegation_chain/revocations.cpp
          identity/delegation_chain/delegation_chain.cpp identity/delegation_chain/identity_file.cpp
  DEPS gfs_wire gfs_file)

gfs_interface(placement)
gfs_implementation(placement round_robin SOURCES placement/round_robin/round_robin.cpp)
gfs_implementation(placement gcrush SOURCES placement/gcrush/gcrush.cpp)

gfs_interface(routing)
gfs_implementation(routing greedy_nearest SOURCES routing/greedy_nearest/greedy_nearest.cpp)
gfs_implementation(routing por SOURCES routing/por/p2_quantile.cpp routing/por/por.cpp)

gfs_interface(redundancy)
gfs_implementation(redundancy replication SOURCES redundancy/replication/replication.cpp)
gfs_implementation(redundancy erasure SOURCES redundancy/erasure/erasure.cpp)

gfs_interface(cipher)
gfs_implementation(cipher plain SOURCES cipher/plain/plain.cpp)
gfs_implementation(cipher aead SOURCES cipher/aead/aead.cpp)

gfs_interface(codec)
gfs_implementation(codec raw SOURCES codec/raw/raw.cpp)
gfs_implementation(codec lz4 SOURCES codec/lz4/lz4.cpp DEPS gfs_wire lz4)

gfs_interface(storage)
gfs_implementation(storage in_memory SOURCES storage/in_memory/in_memory.cpp)
gfs_implementation(storage local_disk SOURCES storage/local_disk/local_disk.cpp
  USES gfs_file DEPS gfs_wire)

gfs_interface(transport)
gfs_implementation(transport in_process SOURCES transport/in_process/in_process.cpp)

gfs_interface(control)
gfs_implementation(control local_store SOURCES control/local_store/local_store.cpp
  USES gfs_file DEPS gfs_wire)
gfs_implementation(control quorum_store
  SOURCES control/quorum_store/records.cpp control/quorum_store/quorum_store.cpp
          control/quorum_store/replica.cpp
  USES gfs_manifest DEPS gfs_wire)

gfs_interface(discovery)
gfs_implementation(discovery static_address_book
  SOURCES discovery/static_address_book/static_address_book.cpp)
gfs_implementation(discovery rendezvous SOURCES discovery/rendezvous/rendezvous.cpp
  DEPS gfs_wire)

find_package(Threads REQUIRED)
gfs_implementation(transport tcp_direct
  SOURCES transport/tcp_direct/session.cpp transport/tcp_direct/tcp_direct.cpp
  USES gfs_net DEPS gfs_wire Threads::Threads)

gfs_library(engine
  SOURCES engine/standard/algorithms.cpp engine/standard/client.cpp engine/standard/guild.cpp
          engine/standard/versions.cpp engine/standard/node.cpp engine/standard/peer.cpp
          engine/standard/repair.cpp engine/standard/segment_io.cpp engine/standard/snapshots.cpp
  USES gfs_chunking_api gfs_liveness_api gfs_write_api gfs_fetch_api gfs_repair_api gfs_identity_api gfs_placement_api gfs_routing_api gfs_redundancy_api gfs_codec_api gfs_cipher_api
       gfs_storage_api gfs_transport_api gfs_control_api gfs_manifest gfs_guild
  DEPS gfs_wire Threads::Threads)

# The registry (Architecture §3): the one place that names implementations and builds them from
# the names guildfs.ini gives; the only target that links the implementations of every module.
get_property(GFS_IMPLEMENTATIONS GLOBAL PROPERTY GFS_IMPLEMENTATIONS)
gfs_library(registry SOURCES registry/registry.cpp
  USES gfs_engine gfs_guild gfs_identity_delegation_chain gfs_control_local_store
       gfs_control_quorum_store gfs_discovery_rendezvous
  DEPS gfs_file gfs_wire ${GFS_IMPLEMENTATIONS})
