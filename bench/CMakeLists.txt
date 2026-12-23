# Microbenchmarks behind the Roadmap's latency gates (Instructions §7). Each prints one JSON line.
function(gfs_bench name)
  add_executable(${name} ${name}.cpp)
  target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tests)
  target_link_libraries(${name} PRIVATE ${ARGN} gfs_warnings)
endfunction()

# The routing simulator, an evaluation tool outside core/: bench_routing and its tests use it.
gfs_library(sim SOURCES sim/sim.cpp USES gfs_routing_api gfs_placement_api)

if(GFS_BASELINES)
  gfs_bench(bench_identity gfs_identity_delegation_chain)
  gfs_bench(bench_placement gfs_placement_gcrush gfs_placement_round_robin)
  gfs_bench(bench_routing gfs_routing_por gfs_routing_greedy_nearest gfs_sim)
  gfs_bench(bench_guild gfs_app)
  gfs_bench(bench_local_store gfs_control_local_store)
else()
  # the submission holds POR alone, so the simulator measures POR alone
  gfs_bench(bench_routing gfs_routing_por gfs_sim)
endif()
