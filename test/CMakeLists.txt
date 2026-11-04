enable_testing()

# ============================================================================
# Helper: add a header-only CoreRaT unit test
# ============================================================================

function(corerat_test name)
    add_executable(${name} ${name}.cpp)
    target_link_libraries(${name} PRIVATE corerat)
    add_test(NAME ${name} COMMAND ${name})
    set_tests_properties(${name} PROPERTIES
        TIMEOUT 30
        LABELS  "unit")
endfunction()

# ============================================================================
# Unit tests
# ============================================================================

corerat_test(test_file)
corerat_test(test_message_id)
corerat_test(test_registry_utils)
corerat_test(test_threading)
corerat_test(test_wire_message_sizing)
corerat_test(test_monotonic_clock)
set_tests_properties(test_monotonic_clock PROPERTIES LABELS "unit;clock;contract")
target_link_options(test_monotonic_clock PRIVATE "LINKER:--wrap=clock_gettime")
if(CORERAT_PLATFORM STREQUAL "EVL")
    target_link_options(test_monotonic_clock PRIVATE
        "LINKER:--wrap=evl_get_self" "LINKER:--wrap=evl_read_clock")
endif()
corerat_test(test_udp)
set_tests_properties(test_udp PROPERTIES SKIP_RETURN_CODE 77 LABELS "unit;network")
add_executable(udp_probe udp_probe.cpp)
target_link_libraries(udp_probe PRIVATE corerat)
if(CORERAT_PLATFORM STREQUAL "EVL")
    target_link_options(udp_probe PRIVATE "LINKER:-z,now")
    corerat_test(test_udp_evl_contract)
    set_tests_properties(test_udp_evl_contract PROPERTIES LABELS "unit;network;contract")
    foreach(symbol IN ITEMS evl_init evl_is_inband evl_get_self evl_net_open_port
            evl_net_query_port evl_net_solicit evl_read_clock socket close setsockopt
            ioctl bind getsockname oob_sendmsg oob_recvmsg)
        target_link_options(test_udp_evl_contract PRIVATE "LINKER:--wrap=${symbol}")
    endforeach()
else()
    target_link_options(test_udp PRIVATE "LINKER:--wrap=connect" "LINKER:--wrap=clock_gettime")
endif()

# RT logger test — requires corerat::Thread which calls evl_attach_self() on EVL.
# Uses corerat_test() helper (links corerat INTERFACE which already carries EVL::evl
# when CORERAT_PLATFORM=EVL).
corerat_test(test_rt_logger)
set_tests_properties(test_rt_logger PROPERTIES
    TIMEOUT 30
    LABELS  "unit;rt")

# ============================================================================
# Router smoke test + ping-pong integration test (only when routers are built)
# ============================================================================

if(CORERAT_BUILD_ROUTERS)
    # ---- Router smoke test ----
    add_executable(test_router_tcp test_router_tcp.cpp)
    target_link_libraries(test_router_tcp PRIVATE corerat)
    if(CORERAT_IPC STREQUAL "TIMS")
        target_link_libraries(test_router_tcp PRIVATE corerat_tims)
    endif()

    add_test(NAME test_router_tcp
        COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/run_router_test.sh
            $<TARGET_FILE:corerat-router-tcp>
            $<TARGET_FILE:test_router_tcp>)
    set_tests_properties(test_router_tcp PROPERTIES
        TIMEOUT 15
        LABELS  "integration")

    # ---- Inter-router peering test (Gap 5) ----
    add_executable(test_router_peer test_router_peer.cpp)
    target_link_libraries(test_router_peer PRIVATE corerat)
    if(CORERAT_IPC STREQUAL "TIMS")
        target_link_libraries(test_router_peer PRIVATE corerat_tims)
    endif()

    add_test(NAME test_router_peer
        COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/run_router_peer_test.sh
            $<TARGET_FILE:corerat-router-tcp>
            $<TARGET_FILE:test_router_peer>)
    set_tests_properties(test_router_peer PROPERTIES
        TIMEOUT 15
        LABELS  "integration")
endif()

# ============================================================================
# Ping-pong integration test — cross-process, same source for TIMS + EVL
# ============================================================================

add_executable(ping_node ping_pong/ping_node.cpp)
target_link_libraries(ping_node PRIVATE corerat)
if(CORERAT_IPC STREQUAL "TIMS")
    target_link_libraries(ping_node PRIVATE corerat_tims)
elseif(CORERAT_IPC STREQUAL "EVL")
    target_link_libraries(ping_node PRIVATE corerat_evl)
endif()
target_include_directories(ping_node PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ping_pong)

add_executable(pong_node ping_pong/pong_node.cpp)
target_link_libraries(pong_node PRIVATE corerat)
if(CORERAT_IPC STREQUAL "TIMS")
    target_link_libraries(pong_node PRIVATE corerat_tims)
elseif(CORERAT_IPC STREQUAL "EVL")
    target_link_libraries(pong_node PRIVATE corerat_evl)
endif()
target_include_directories(pong_node PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ping_pong)

if(CORERAT_IPC STREQUAL "TIMS" AND CORERAT_BUILD_ROUTERS)
    # TIMS: start router + two processes
    add_test(NAME test_pingpong
        COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/run_pingpong_test.sh
            $<TARGET_FILE:corerat-router-tcp>
            $<TARGET_FILE:pong_node>
            $<TARGET_FILE:ping_node>
            100)
    set_tests_properties(test_pingpong PROPERTIES
        TIMEOUT 30
        LABELS  "integration")
elseif(CORERAT_IPC STREQUAL "EVL")
    # EVL: direct SHM ring — no router on the data path
    add_test(NAME test_pingpong
        COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/run_pingpong_test.sh
            ""
            $<TARGET_FILE:pong_node>
            $<TARGET_FILE:ping_node>
            100)
    set_tests_properties(test_pingpong PROPERTIES
        TIMEOUT 30
        LABELS  "integration")
endif()

# ---- EVL single-binary LOCAL-mode latency benchmark ----
# Requires the EVL IPC backend: corerat_evl carries CORERAT_IPC_EVL, without which
# evl_pingpong compiles to a stub that exits non-zero.
if(CORERAT_PLATFORM STREQUAL "EVL" AND CORERAT_IPC STREQUAL "EVL")
    add_executable(evl_pingpong ping_pong/evl_pingpong.cpp)
    target_link_libraries(evl_pingpong PRIVATE corerat corerat_evl)
    target_include_directories(evl_pingpong PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ping_pong)

    add_test(NAME test_evl_pingpong
        COMMAND $<TARGET_FILE:evl_pingpong> --count 100)
    set_tests_properties(test_evl_pingpong PROPERTIES
        TIMEOUT 30
        LABELS  "integration")
endif()
