cmake_minimum_required(VERSION 3.16)
project(video_protocol_cpp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Threads REQUIRED)
include_directories(${CMAKE_SOURCE_DIR}/include)

# Dependencias compiladas por scripts/fetch_deps.sh en deps/ (ignorado por git).
set(DEPS_DIR "${CMAKE_SOURCE_DIR}/deps" CACHE PATH "Directorio de dependencias (scripts/fetch_deps.sh)")
set(PICOQUIC_ROOT "${DEPS_DIR}/picoquic" CACHE PATH "Ruta a picoquic (compilado en el árbol)")
set(PICOTLS_ROOT  "${DEPS_DIR}/picotls"  CACHE PATH "Ruta a picotls (compilado en el árbol)")

# ============================================================================
# Núcleo de video (sin QUIC ni radio)
# ============================================================================
add_library(video_protocol_core STATIC
    src/priority_classifier.cpp
    src/nalu_parser.cpp
    src/packetizer.cpp
    src/video_header.cpp
    src/packet_scheduler.cpp
    src/udp_transport.cpp
    src/sender_metrics.cpp
    src/receiver_metrics.cpp
    src/ffmpeg_video_source.cpp
    src/reorder_buffer.cpp
    src/datagram_queue.cpp
)
target_link_libraries(video_protocol_core PUBLIC Threads::Threads)
target_compile_options(video_protocol_core PRIVATE -Wall -Wextra)

add_executable(capture src/capture.cpp)
target_link_libraries(capture PRIVATE video_protocol_core)

add_executable(receiver_nalu src/receiver_nalu.cpp)
target_link_libraries(receiver_nalu PRIVATE video_protocol_core)

add_executable(test_scheduler src/test_scheduler.cpp)
target_link_libraries(test_scheduler PRIVATE video_protocol_core)

# ============================================================================
# QUIC (picoquic + picotls)
# ============================================================================
find_library(PICOQUIC_CORE_LIB      NAMES picoquic-core      PATHS "${PICOQUIC_ROOT}" NO_DEFAULT_PATH)
find_library(PICOQUIC_LOG_LIB       NAMES picoquic-log       PATHS "${PICOQUIC_ROOT}" NO_DEFAULT_PATH)
find_library(PICOTLS_CORE_LIB       NAMES picotls-core       PATHS "${PICOTLS_ROOT}" NO_DEFAULT_PATH)
find_library(PICOTLS_OPENSSL_LIB    NAMES picotls-openssl    PATHS "${PICOTLS_ROOT}" NO_DEFAULT_PATH)
find_library(PICOTLS_MINICRYPTO_LIB NAMES picotls-minicrypto PATHS "${PICOTLS_ROOT}" NO_DEFAULT_PATH)
find_library(PICOTLS_FUSION_LIB     NAMES picotls-fusion     PATHS "${PICOTLS_ROOT}" NO_DEFAULT_PATH)
find_package(OpenSSL)

set(HAVE_PICOQUIC ON)
if (NOT PICOQUIC_CORE_LIB OR NOT PICOQUIC_LOG_LIB OR NOT PICOTLS_CORE_LIB
    OR NOT PICOTLS_OPENSSL_LIB OR NOT OpenSSL_FOUND)
    message(WARNING
        "No se encontraron picoquic/picotls/OpenSSL: se omiten capture_quic, "
        "receiver_nalu_quic y quic_probe. Corre scripts/fetch_deps.sh.")
    set(HAVE_PICOQUIC OFF)
endif()
if (NOT PICOTLS_MINICRYPTO_LIB)
    set(PICOTLS_MINICRYPTO_LIB "")
endif()
if (NOT PICOTLS_FUSION_LIB)
    # picotls-fusion solo existe en x86_64 con AES-NI.
    set(PICOTLS_FUSION_LIB "")
endif()

if (HAVE_PICOQUIC)
    add_library(quic_core STATIC
        src/quic_multipath_transport.cpp
        src/quic_multipath_receiver.cpp
        src/path_switch_input.cpp
    )
    target_include_directories(quic_core PUBLIC
        "${PICOQUIC_ROOT}/picoquic"
        "${PICOQUIC_ROOT}/loglib"
        "${PICOTLS_ROOT}/include"
    )
    target_link_libraries(quic_core PUBLIC
        video_protocol_core
        ${PICOQUIC_LOG_LIB}
        ${PICOQUIC_CORE_LIB}
        ${PICOTLS_OPENSSL_LIB}
        ${PICOTLS_MINICRYPTO_LIB}
        ${PICOTLS_FUSION_LIB}
        ${PICOTLS_CORE_LIB}
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
    )
    target_compile_options(quic_core PRIVATE -Wall)

    add_executable(capture_quic capture_quic.cpp)
    target_link_libraries(capture_quic PRIVATE quic_core)
    target_compile_options(capture_quic PRIVATE -Wall)

    add_executable(receiver_nalu_quic receiver_nalu_quic.cpp)
    target_link_libraries(receiver_nalu_quic PRIVATE quic_core)
    target_compile_options(receiver_nalu_quic PRIVATE -Wall)

    add_executable(quic_probe tools/quic_probe.cpp)
    target_link_libraries(quic_probe PRIVATE quic_core)
    target_compile_options(quic_probe PRIVATE -Wall)
endif()

# ============================================================================
# Módem SDR (liquid-dsp + libbladeRF)
# ============================================================================
find_library(LIBBLADERF_LIB NAMES bladeRF)
find_path(LIBBLADERF_INCLUDE_DIR NAMES libbladeRF.h)
find_library(LIQUID_LIB NAMES liquid PATHS "${DEPS_DIR}/install/lib64" "${DEPS_DIR}/install/lib")
find_path(LIQUID_INCLUDE_DIR NAMES liquid/liquid.h PATHS "${DEPS_DIR}/install/include")

if (LIBBLADERF_LIB AND LIBBLADERF_INCLUDE_DIR AND LIQUID_LIB AND LIQUID_INCLUDE_DIR)
    set(HAVE_RF ON)
    add_library(rf_phy STATIC
        src/rf/ofdm_phy.cpp
        src/rf/radio_backend.cpp
    )
    target_include_directories(rf_phy PUBLIC "${LIQUID_INCLUDE_DIR}" "${LIBBLADERF_INCLUDE_DIR}")
    target_link_libraries(rf_phy PUBLIC ${LIBBLADERF_LIB} ${LIQUID_LIB} Threads::Threads)
    target_compile_options(rf_phy PRIVATE -Wall -Wextra)

    add_executable(rf_modem rf_modem.cpp)
    target_link_libraries(rf_modem PRIVATE rf_phy)
    target_compile_options(rf_modem PRIVATE -Wall -Wextra)

    add_executable(iq_tool tools/iq_tool.cpp)
    target_link_libraries(iq_tool PRIVATE rf_phy)
else()
    set(HAVE_RF OFF)
    message(WARNING "rf_modem omitido: libbladeRF='${LIBBLADERF_LIB}' "
                    "liquid='${LIQUID_LIB}' liquid.h='${LIQUID_INCLUDE_DIR}'. "
                    "Corre scripts/fetch_deps.sh.")
endif()

# ============================================================================
# Pruebas (GoogleTest + CTest)
# ============================================================================
enable_testing()
list(APPEND CMAKE_PREFIX_PATH "${DEPS_DIR}/install")   # GoogleTest de scripts/fetch_deps.sh
find_package(GTest)
if (GTest_FOUND)
    add_subdirectory(tests)
else()
    message(WARNING "GoogleTest no encontrado (scripts/fetch_deps.sh o dnf install gtest-devel): se omiten las pruebas.")
endif()
