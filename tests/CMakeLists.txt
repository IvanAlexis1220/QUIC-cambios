# Pruebas: unitarias (GoogleTest) e integración (scripts, sin root).
#   ctest --test-dir build -L unit          solo unitarias (segundos)
#   ctest --test-dir build -L integration   escalera veth/null/sim en namespaces
#   build/tests/phy_tests --gtest_filter='*FerVsSnr*'   imprime la tabla FER vs SNR

include(GoogleTest)

add_executable(unit_tests
    unit/video_header_test.cpp
    unit/packetizer_test.cpp
    unit/nalu_parser_test.cpp
    unit/reorder_buffer_test.cpp
    unit/datagram_queue_test.cpp
)
target_link_libraries(unit_tests PRIVATE video_protocol_core GTest::gtest_main)
target_compile_options(unit_tests PRIVATE -Wall -Wextra)
gtest_discover_tests(unit_tests PROPERTIES LABELS unit)

if (HAVE_RF)
    add_executable(phy_tests unit/ofdm_phy_test.cpp)
    target_link_libraries(phy_tests PRIVATE rf_phy GTest::gtest_main)
    target_compile_options(phy_tests PRIVATE -Wall -Wextra)
    gtest_discover_tests(phy_tests PROPERTIES LABELS unit DISCOVERY_TIMEOUT 30)
endif()

# Integración: requieren user namespaces sin privilegios (unshare --user --net).
set(LADDER "${CMAKE_SOURCE_DIR}/tests/integration/ladder.sh")
set(_int_env "BUILD_DIR=${CMAKE_BINARY_DIR}")
add_test(NAME integration_veth COMMAND ${LADDER} veth --count 100)
if (HAVE_RF)
    add_test(NAME integration_null     COMMAND ${LADDER} null --count 100)
    add_test(NAME integration_null_netem COMMAND ${LADDER} null --count 200
             --netem "rate 1200kbit delay 10ms loss 2%" --min-delivery 0.9)
    add_test(NAME integration_sim      COMMAND ${LADDER} sim --snr 25 --count 100)
    add_test(NAME integration_sim_harsh COMMAND ${LADDER} sim --snr 12
             --sim-args "--sim-cfo 2000 --sim-drop 0.01" --count 200 --min-delivery 0.9)
    add_test(NAME integration_sim_video COMMAND ${LADDER} sim --snr 25 --count 50 --video 15)
endif()
get_property(_all DIRECTORY PROPERTY TESTS)
foreach(t IN LISTS _all)
    if (t MATCHES "^integration_")
        set_tests_properties(${t} PROPERTIES LABELS integration RUN_SERIAL TRUE
                             TIMEOUT 300 ENVIRONMENT "${_int_env}")
    endif()
endforeach()
