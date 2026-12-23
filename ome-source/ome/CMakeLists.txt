cmake_minimum_required(VERSION 3.22)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
project(ome VERSION 1.0 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
option(OME_BUILD_BENCH "Build benchmarks" ON)
option(OME_FUZZ "Build Clang libFuzzer targets" OFF)
set(OME_SANITIZE "" CACHE STRING "Sanitizers e.g. address,undefined or thread")
include(CTest)
include(FetchContent)
find_package(Threads REQUIRED)
if(BUILD_TESTING)
  find_package(GTest CONFIG QUIET)
  if(NOT GTest_FOUND)
    FetchContent_Declare(googletest
      URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.16.0
      URL_HASH SHA256=78c676fc63881529bf97bf9d45948d905a66833fbfa5318ea2cd7478cb98f399)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
  endif()
endif()
if(OME_BUILD_BENCH)
  find_package(benchmark CONFIG QUIET)
  if(NOT benchmark_FOUND)
    FetchContent_Declare(googlebenchmark
      URL https://codeload.github.com/google/benchmark/tar.gz/refs/tags/v1.10.0
      URL_HASH SHA256=acc5c7c0fbed855c4aaa2d7c3c36fb82b0c15c28f4e151e3f679c2fc0aa404af)
    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googlebenchmark)
  endif()
endif()
if(OME_SANITIZE)
  add_compile_options(-fsanitize=${OME_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${OME_SANITIZE})
endif()
# P27 compiler experiments. Choose the optimization level through
# CMAKE_CXX_FLAGS_RELEASE (see CMakePresets.json).
option(OME_LTO "Link-time optimization for project targets" OFF)
if(OME_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT ome_ipo OUTPUT ome_ipo_log LANGUAGES CXX)
  if(NOT ome_ipo)
    message(FATAL_ERROR "OME_LTO: ${ome_ipo_log}")
  endif()
  set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()
# Profile-guided optimization (GCC): build with "generate", run a training
# workload, then build with "use". Profile names are relative to the build
# directory, so the use build may live in a different directory.
set(OME_PGO "" CACHE STRING "Profile-guided optimization: generate, use or empty")
set(OME_PGO_DIR "${CMAKE_BINARY_DIR}/pgo-profile" CACHE PATH "Directory of .gcda profiles")
if(OME_PGO)
  if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    message(FATAL_ERROR "OME_PGO currently supports GCC only")
  endif()
  set(ome_pgo_prefix -fprofile-prefix-path=${CMAKE_BINARY_DIR})
  if(OME_PGO STREQUAL "generate")
    add_compile_options(-fprofile-generate=${OME_PGO_DIR} ${ome_pgo_prefix} -fprofile-update=atomic)
    add_link_options(-fprofile-generate=${OME_PGO_DIR})
  elseif(OME_PGO STREQUAL "use")
    # Partial training keeps code the training run never reached optimized
    # for speed rather than size.
    add_compile_options(-fprofile-use=${OME_PGO_DIR} ${ome_pgo_prefix} -fprofile-partial-training
                        -Wno-missing-profile)
    add_link_options(-fprofile-use=${OME_PGO_DIR})
  else()
    message(FATAL_ERROR "OME_PGO must be generate, use or empty")
  endif()
endif()
add_library(ome_contracts INTERFACE)
target_include_directories(ome_contracts INTERFACE include)
target_compile_features(ome_contracts INTERFACE cxx_std_20)
add_library(ome_infra INTERFACE)
target_include_directories(ome_infra INTERFACE include)
target_link_libraries(ome_infra INTERFACE Threads::Threads)
add_library(ome_core INTERFACE)
target_link_libraries(ome_core INTERFACE ome_contracts ome_infra)
add_library(ome_sim INTERFACE)
target_link_libraries(ome_sim INTERFACE ome_core)
add_library(ome_recon INTERFACE)
target_link_libraries(ome_recon INTERFACE ome_sim)
add_library(ome_md INTERFACE)
target_link_libraries(ome_md INTERFACE ome_contracts)
add_library(ome_verify INTERFACE)
target_link_libraries(ome_verify INTERFACE ome_core ome_sim)
target_include_directories(ome_verify INTERFACE .)
# Simulated traders (P39). Header-only; drives the engine in process.
add_compile_options(-Wall -Wextra -Wpedantic)

if(BUILD_TESTING)
  function(ome_tests lane)
    add_executable(ome_${lane}_tests ${ARGN})
    target_link_libraries(ome_${lane}_tests PRIVATE ome_${lane} GTest::gtest_main)
    add_test(NAME ${lane} COMMAND ome_${lane}_tests)
    set_tests_properties(${lane} PROPERTIES TIMEOUT 120)
  endfunction()
  ome_tests(core tests/unit/core.cpp tests/unit/book_view.cpp tests/unit/recovery.cpp
            tests/unit/iceberg.cpp tests/unit/allocation.cpp
            tests/unit/auction.cpp tests/unit/risk.cpp tests/unit/state_digest.cpp)
  ome_tests(verify tests/reference/verify.cpp tests/reference/state_digest_verify.cpp
            tests/reference/sim_flow.cpp)
  ome_tests(recon tests/unit/recon_feed.cpp tests/unit/recon_depth.cpp
            tests/unit/recon_subscriber.cpp tests/unit/recon_channel.cpp)
  ome_tests(infra tests/unit/infra.cpp tests/stress/infra_spsc.cpp tests/unit/infra_persist.cpp
            tests/unit/hash_maps.cpp tests/unit/state_log.cpp tests/unit/arena.cpp
            tests/unit/order_allocators.cpp tests/unit/order_layouts.cpp
            tests/unit/simd_batch.cpp)
  target_sources(ome_infra_tests PRIVATE tests/unit/wait.cpp)
  ome_tests(sim tests/unit/sim_ledger.cpp tests/unit/sim_market_view.cpp
            tests/unit/sim_quote.cpp tests/unit/sim_market_maker.cpp
            tests/unit/sim_flow.cpp tests/unit/sim_simulation.cpp tests/unit/sim_maker_replay.cpp
            tests/unit/sim_report.cpp tests/unit/sim_random.cpp tests/unit/sim_scenario.cpp
            tests/unit/sim_generator.cpp tests/unit/sim_stats.cpp tests/unit/sim_replay.cpp)
  ome_tests(md tests/unit/md_packet.cpp tests/unit/md_feed.cpp tests/unit/md_faults.cpp)
  target_link_libraries(ome_md_tests PRIVATE ome_core)
endif()

# P47: single-threaded Raft state machine and deterministic cluster simulator.
add_library(ome_raft INTERFACE)
target_link_libraries(ome_raft INTERFACE ome_infra)
target_compile_features(ome_raft INTERFACE cxx_std_20)
if(BUILD_TESTING)
  ome_tests(raft tests/raft/log.cpp tests/raft/node.cpp tests/raft/commit.cpp
            tests/raft/sim.cpp tests/raft/checker.cpp
            tests/raft/scenarios.cpp tests/raft/fuzz.cpp tests/raft/file_storage.cpp
            tests/raft/engine.cpp)
  target_link_libraries(ome_raft_tests PRIVATE ome_core)
endif()
if(OME_FUZZ)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "OME_FUZZ requires Clang")
  endif()
  foreach(name book codec)
    add_executable(ome_fuzz_${name} tests/fuzz/${name}.cpp)
    target_link_libraries(ome_fuzz_${name} PRIVATE ome_verify)
    target_compile_options(ome_fuzz_${name} PRIVATE -fsanitize=fuzzer)
    target_link_options(ome_fuzz_${name} PRIVATE -fsanitize=fuzzer)
  endforeach()
endif()

add_executable(ome_replay apps/replay.cpp)
target_link_libraries(ome_replay PRIVATE ome_verify)
add_executable(ome_replica apps/replica.cpp)
target_link_libraries(ome_replica PRIVATE ome_core)
# Target name differs from the ome_sim library; the binary is still ome_sim.
add_executable(ome_sim_app apps/sim.cpp)
target_link_libraries(ome_sim_app PRIVATE ome_sim)
set_target_properties(ome_sim_app PROPERTIES OUTPUT_NAME ome_sim)
add_executable(ome_recon_app apps/recon.cpp)
target_link_libraries(ome_recon_app PRIVATE ome_recon)
set_target_properties(ome_recon_app PROPERTIES OUTPUT_NAME ome_recon)
if(OME_BUILD_BENCH)
  add_executable(ome_bench_compare bench/compare.cpp)
  foreach(suffix "" "_baseline")
    add_executable(ome_bench${suffix} bench/order_book_bench.cpp bench/infra.cpp bench/levels.cpp
                   bench/state_digest.cpp bench/replica.cpp)
    target_link_libraries(ome_bench${suffix} PRIVATE ome_verify benchmark::benchmark_main)
    add_executable(ome_latency${suffix} bench/latency.cpp)
    target_link_libraries(ome_latency${suffix} PRIVATE ome_verify)
  endforeach()
  target_compile_definitions(ome_bench_baseline PRIVATE OME_BASELINE)
  add_executable(ome_market_maker_bench bench/market_maker.cpp)
  target_link_libraries(ome_market_maker_bench PRIVATE ome_sim benchmark::benchmark_main)
  add_executable(ome_sim_latency bench/sim_latency.cpp)
  target_include_directories(ome_sim_latency PRIVATE .)
  target_link_libraries(ome_sim_latency PRIVATE ome_sim)
  add_executable(ome_hash_lab bench/hash_lab.cpp)
  target_link_libraries(ome_hash_lab PRIVATE ome_verify)
  add_executable(ome_false_sharing bench/false_sharing.cpp)
  target_link_libraries(ome_false_sharing PRIVATE ome_verify)
  add_executable(ome_branch_lab bench/branch_lab.cpp)
  target_link_libraries(ome_branch_lab PRIVATE ome_verify)
  add_executable(ome_engine_stream bench/engine_stream.cpp)
  target_link_libraries(ome_engine_stream PRIVATE ome_verify)
  add_executable(ome_alloc_lab bench/alloc_lab.cpp)
  target_link_libraries(ome_alloc_lab PRIVATE ome_verify)
  add_executable(ome_layout_lab bench/layout_lab.cpp)
  target_link_libraries(ome_layout_lab PRIVATE ome_verify)
  target_compile_definitions(ome_latency_baseline PRIVATE OME_BASELINE)
  # P28: wait-policy scheduling lab.
  add_executable(ome_sched_lab bench/sched_lab.cpp)
  target_include_directories(ome_sched_lab PRIVATE .)
  target_link_libraries(ome_sched_lab PRIVATE ome_core)
endif()

add_library(ome_client_lib src/net/client.cpp)
add_library(ome::client ALIAS ome_client_lib)
target_link_libraries(ome_client_lib PUBLIC ome_contracts)
set_target_properties(ome_client_lib PROPERTIES OUTPUT_NAME ome_client)
add_library(ome_net src/net/server.cpp)
target_link_libraries(ome_net PUBLIC ome_contracts PRIVATE ome_core)
target_include_directories(ome_net PRIVATE .)
add_executable(ome_server apps/server.cpp)
target_link_libraries(ome_server PRIVATE ome_net)
add_executable(ome_client apps/client.cpp)
target_link_libraries(ome_client PRIVATE ome::client)
add_executable(ome_market_maker apps/market_maker.cpp)
target_link_libraries(ome_market_maker PRIVATE ome_sim)
add_executable(ome_loadgen apps/loadgen.cpp)
target_include_directories(ome_loadgen PRIVATE .)
target_link_libraries(ome_loadgen PRIVATE ome::client ome_infra)
if(BUILD_TESTING)
  if(NOT OME_SANITIZE STREQUAL "thread")
    add_executable(ome_allocation_tests tests/unit/allocations.cpp)
    target_link_libraries(ome_allocation_tests PRIVATE ome_core GTest::gtest_main)
    add_test(NAME allocation COMMAND ome_allocation_tests)
  endif()
endif()

if(BUILD_TESTING)
  add_executable(ome_branch_tests tests/unit/branch_kernels.cpp)
  target_link_libraries(ome_branch_tests PRIVATE ome_verify GTest::gtest_main)
  add_test(NAME branch COMMAND ome_branch_tests)
  ome_tests(net tests/unit/net.cpp tests/unit/net_server.cpp tests/unit/net_state.cpp)
  target_link_libraries(ome_net_tests PRIVATE ome::client)
  target_compile_definitions(ome_net_tests PRIVATE OME_SERVER_PATH="$<TARGET_FILE:ome_server>"
                             OME_REPLAY_PATH="$<TARGET_FILE:ome_replay>"
                             OME_REPLICA_PATH="$<TARGET_FILE:ome_replica>")
  add_dependencies(ome_net_tests ome_server ome_replay ome_replica)
  # P28: wait policies through the pipeline and the server option.
  add_executable(ome_sched_tests tests/unit/sched_pipeline.cpp)
  target_include_directories(ome_sched_tests PRIVATE .)
  target_link_libraries(ome_sched_tests PRIVATE ome_core ome::client GTest::gtest_main)
  target_compile_definitions(ome_sched_tests PRIVATE OME_SERVER_PATH="$<TARGET_FILE:ome_server>")
  add_dependencies(ome_sched_tests ome_server)
  add_test(NAME sched COMMAND ome_sched_tests)
  set_tests_properties(sched PROPERTIES TIMEOUT 120)
endif()

# P34: gateway and matcher in separate processes over a shared-memory ring.
add_library(ome_ipc src/ipc/shm_server.cpp src/ipc/shm_client.cpp)
target_include_directories(ome_ipc PRIVATE .)
target_link_libraries(ome_ipc PUBLIC ome_contracts ome_infra PRIVATE ome_core)
add_executable(ome_shm_server apps/shm_server.cpp)
target_link_libraries(ome_shm_server PRIVATE ome_ipc)
add_executable(ome_shm_gateway apps/shm_gateway.cpp)
target_link_libraries(ome_shm_gateway PRIVATE ome_ipc)
if(BUILD_TESTING)
  add_executable(ome_ipc_tests tests/unit/ipc_ring.cpp tests/unit/ipc_server.cpp
                             tests/unit/ipc_restart.cpp)
  target_include_directories(ome_ipc_tests PRIVATE .)
  target_link_libraries(ome_ipc_tests PRIVATE ome_ipc ome_core ome::client GTest::gtest_main)
  target_compile_definitions(ome_ipc_tests PRIVATE OME_SERVER_PATH="$<TARGET_FILE:ome_server>"
                             OME_SHM_SERVER_PATH="$<TARGET_FILE:ome_shm_server>"
                             OME_SHM_GATEWAY_PATH="$<TARGET_FILE:ome_shm_gateway>")
  add_dependencies(ome_ipc_tests ome_server ome_shm_server ome_shm_gateway)
  add_test(NAME ipc COMMAND ome_ipc_tests)
  set_tests_properties(ipc PROPERTIES TIMEOUT 180)
endif()

# P29 market data: sockets for the feed (UDP) and its recovery service (TCP).
add_library(ome_md_net src/md/net.cpp)
target_link_libraries(ome_md_net PUBLIC ome_md Threads::Threads)
add_executable(ome_md_publisher apps/md_publisher.cpp)
target_include_directories(ome_md_publisher PRIVATE .)
target_link_libraries(ome_md_publisher PRIVATE ome_md_net ome_core)
add_executable(ome_md_subscriber apps/md_subscriber.cpp)
target_link_libraries(ome_md_subscriber PRIVATE ome_md_net)
if(OME_BUILD_BENCH)
  add_executable(ome_md_bench bench/md_bench.cpp)
  target_include_directories(ome_md_bench PRIVATE .)
  target_link_libraries(ome_md_bench PRIVATE ome_md_net ome_core)
endif()
if(BUILD_TESTING)
  ome_tests(md_net tests/unit/md_net.cpp tests/unit/md_integration.cpp)
  target_link_libraries(ome_md_net_tests PRIVATE ome_core)
endif()

# Each public header must provide its own includes.
option(OME_HEADER_CHECKS "Compile public headers individually" OFF)
if(OME_HEADER_CHECKS)
  file(GLOB_RECURSE public_headers CONFIGURE_DEPENDS RELATIVE
       "${PROJECT_SOURCE_DIR}/include" "include/ome/*.hpp")
  add_library(ome_header_checks OBJECT)
  target_link_libraries(ome_header_checks PRIVATE ome_contracts)
  foreach(header IN LISTS public_headers)
    string(REPLACE "/" "_" unit "${header}")
    set(source "${CMAKE_CURRENT_BINARY_DIR}/check_${unit}.cpp")
    file(GENERATE OUTPUT "${source}" CONTENT "#include <${header}>\n")
    target_sources(ome_header_checks PRIVATE "${source}")
  endforeach()
endif()

if(BUILD_TESTING)
  # P45: checkpoint checksums are identical across fresh processes and pinned.
  add_test(NAME state_checksum
           COMMAND ${CMAKE_COMMAND} -DREPLAY=$<TARGET_FILE:ome_replay>
                   -DWORK=${CMAKE_CURRENT_BINARY_DIR}/state_checksum
                   -DGOLDEN=${PROJECT_SOURCE_DIR}/tests/golden/p45_flow_seed42.state
                   -P ${PROJECT_SOURCE_DIR}/tests/scripts/state_checksum.cmake)
endif()

if(BUILD_TESTING)
  # P44: primary and replica engines.
  add_executable(ome_replica_tests tests/unit/replica.cpp)
  target_link_libraries(ome_replica_tests PRIVATE ome_core GTest::gtest_main)
  add_test(NAME replica COMMAND ome_replica_tests)
  set_tests_properties(replica PROPERTIES TIMEOUT 120)
endif()

# P30: FIX 4.4 order entry. Header-only codec and session; the gateway process
# forwards to ome_server over the binary protocol. See docs/protocols/fix.md.
add_library(ome_fix INTERFACE)
target_link_libraries(ome_fix INTERFACE ome_contracts)
if(BUILD_TESTING)
  ome_tests(fix tests/unit/fix_codec.cpp tests/unit/fix_orders.cpp
            tests/unit/fix_session.cpp tests/unit/fix_store.cpp)
  target_link_libraries(ome_fix_tests PRIVATE ome_core)
endif()
add_library(ome_fix_net src/fix/gateway.cpp)
target_link_libraries(ome_fix_net PUBLIC ome_fix PRIVATE ome::client)
add_executable(ome_fix_gateway apps/fix_gateway.cpp)
target_link_libraries(ome_fix_gateway PRIVATE ome_fix_net)
if(BUILD_TESTING)
  add_executable(ome_fix_gateway_tests tests/unit/fix_gateway.cpp)
  target_link_libraries(ome_fix_gateway_tests PRIVATE ome_fix GTest::gtest_main)
  target_compile_definitions(ome_fix_gateway_tests PRIVATE
    OME_SERVER_PATH="$<TARGET_FILE:ome_server>"
    OME_FIX_GATEWAY_PATH="$<TARGET_FILE:ome_fix_gateway>")
  add_dependencies(ome_fix_gateway_tests ome_server ome_fix_gateway)
  add_test(NAME fix_gateway COMMAND ome_fix_gateway_tests)
  set_tests_properties(fix_gateway PROPERTIES TIMEOUT 120)
endif()
if(OME_BUILD_BENCH)
  add_executable(ome_fix_bench bench/fix_codec.cpp)
  target_link_libraries(ome_fix_bench PRIVATE ome_fix benchmark::benchmark_main)
endif()

if(BUILD_TESTING)
  # Record a short run with buying and selling periods, then rebuild the
  # bot's ledger from the recording alone.
  set(mm_stream ${CMAKE_CURRENT_BINARY_DIR}/market_maker_test.bin)
  add_test(NAME market_maker_run
           COMMAND ome_market_maker run --periods balanced:300,buying:300,selling:300
                   --take 40 --bias 90 --limit 40 --record ${mm_stream})
  add_test(NAME market_maker_replay COMMAND ome_market_maker replay ${mm_stream})
  add_test(NAME market_maker_journal COMMAND ome_replay --journal ${mm_stream})
  set_tests_properties(market_maker_run PROPERTIES FIXTURES_SETUP mm_stream)
  set_tests_properties(market_maker_replay market_maker_journal PROPERTIES FIXTURES_REQUIRED mm_stream)
  add_test(NAME market_maker_sweep
           COMMAND ome_market_maker sweep --periods balanced:200,selling:200
                   --spreads 1,3 --skews 0,20 --seeds 2)
  add_test(NAME market_maker_usage COMMAND ome_market_maker run --limit 0)
  set_tests_properties(market_maker_usage PROPERTIES WILL_FAIL TRUE)
endif()

# P42 latency simulator: deterministic discrete-event timing around the engine.
add_library(ome_simtime INTERFACE)
target_link_libraries(ome_simtime INTERFACE ome_core)
add_executable(ome_latency_sim apps/latency_sim.cpp)
target_link_libraries(ome_latency_sim PRIVATE ome_simtime)
add_executable(ome_momentum apps/momentum.cpp)
target_link_libraries(ome_momentum PRIVATE ome_simtime)
if(OME_BUILD_BENCH)
  add_executable(ome_bench_simtime bench/latency_sim.cpp)
  target_include_directories(ome_bench_simtime PRIVATE .)
  target_link_libraries(ome_bench_simtime PRIVATE ome_simtime benchmark::benchmark_main)
endif()
if(BUILD_TESTING)
  ome_tests(simtime tests/unit/simtime.cpp tests/unit/latency_sim.cpp
            tests/unit/momentum.cpp)
  # Same stream and seed twice must print the same fingerprint.
  add_test(NAME latency_sim_cli COMMAND sh -c
    "$<TARGET_FILE:ome_replay> --generate sim_flow.bin 5000 42 >/dev/null && \
     a=$($<TARGET_FILE:ome_latency_sim> sim_flow.bin --entry 3000:2000 --slow 20000:90000:4000:15000:300 | grep -o 'fingerprint=[0-9a-f]*') && \
     b=$($<TARGET_FILE:ome_latency_sim> sim_flow.bin --entry 3000:2000 --slow 20000:90000:4000:15000:300 | grep -o 'fingerprint=[0-9a-f]*') && \
     test -n \"$a\" && test \"$a\" = \"$b\"")
  # P40: the same seeds must reproduce the bot's run exactly.
  add_test(NAME momentum_cli COMMAND sh -c
    "a=$($<TARGET_FILE:ome_momentum> --duration 30000000 --decisions) && \
     b=$($<TARGET_FILE:ome_momentum> --duration 30000000 --decisions) && \
     echo \"$a\" | grep -q '^decisions=[1-9]' && test \"$a\" = \"$b\"")
endif()

add_executable(ome_raft_sim apps/raft_sim.cpp)
target_link_libraries(ome_raft_sim PRIVATE ome_raft)
