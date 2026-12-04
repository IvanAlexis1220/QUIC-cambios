cmake_minimum_required(VERSION 3.16)
project(video_protocol_cpp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

include_directories(${CMAKE_SOURCE_DIR}/include)

add_library(video_protocol_core
    src/priority_classifier.cpp
    src/nalu_parser.cpp
    src/packetizer.cpp
    src/video_header.cpp
    src/packet_scheduler.cpp
    src/udp_transport.cpp
    src/sender_metrics.cpp
    src/receiver_metrics.cpp
    src/ffmpeg_video_source.cpp
)

add_executable(capture src/capture.cpp)
target_link_libraries(capture PRIVATE video_protocol_core)

add_executable(receiver_nalu src/receiver_nalu.cpp)
target_link_libraries(receiver_nalu PRIVATE video_protocol_core)

add_executable(test_scheduler src/test_scheduler.cpp)
target_link_libraries(test_scheduler PRIVATE video_protocol_core)

# ============================================================================
# ADICIONES a tu CMakeLists.txt existente para soportar QUIC multipath.
# No tengo el contenido de tu CMakeLists.txt actual (no estaba entre los
# archivos del proyecto que compartiste), así que esto está pensado para
# COPIAR/PEGAR y adaptar, no para reemplazar el archivo completo.
# ============================================================================

# --- 1. picoquic / picotls como dependencias externas ---
#
# picoquic no se instala vía apt; hay que compilarlo tú mismo. Desde la raíz
# de tu workspace (fuera de este repo, o como submódulo):
#
#   git clone https://github.com/h2o/picotls.git
#   cd picotls && git submodule init && git submodule update
#   cmake . && make -j$(nproc)
#   cd ..
#
#   git clone https://github.com/private-octopus/picoquic.git
#   cd picoquic
#   cmake . && make -j$(nproc)
#   cd ..
#
# Esto genera libpicoquic-core.a, libpicoquic-log.a (opcional) dentro de
# picoquic/, y libpicotls-core.a, libpicotls-openssl.a dentro de picotls/.
#
# Ajusta estas rutas a donde hayas clonado ambos repos:
set(PICOQUIC_ROOT "${CMAKE_SOURCE_DIR}/../picoquic" CACHE PATH "Ruta a picoquic")
set(PICOTLS_ROOT  "${CMAKE_SOURCE_DIR}/../picotls"  CACHE PATH "Ruta a picotls")

find_library(PICOQUIC_CORE_LIB      NAMES picoquic-core      PATHS "${PICOQUIC_ROOT}")
find_library(PICOTLS_CORE_LIB       NAMES picotls-core       PATHS "${PICOTLS_ROOT}")
find_library(PICOTLS_OPENSSL_LIB    NAMES picotls-openssl    PATHS "${PICOTLS_ROOT}")
find_library(PICOTLS_MINICRYPTO_LIB NAMES picotls-minicrypto PATHS "${PICOTLS_ROOT}")
find_library(PICOTLS_FUSION_LIB     NAMES picotls-fusion     PATHS "${PICOTLS_ROOT}")
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

set(HAVE_PICOQUIC ON)
if (NOT PICOQUIC_CORE_LIB OR NOT PICOTLS_CORE_LIB OR NOT PICOTLS_OPENSSL_LIB)
    # Antes era FATAL_ERROR: en un nodo sin picoquic tampoco se podía compilar
    # rf_modem (que no depende de QUIC).
    message(WARNING
        "No se encontraron las libs de picoquic/picotls: se omiten capture_quic "
        "y receiver_nalu_quic. Verifica PICOQUIC_ROOT/PICOTLS_ROOT.")
    set(HAVE_PICOQUIC OFF)
endif()
if (NOT PICOTLS_MINICRYPTO_LIB)
    set(PICOTLS_MINICRYPTO_LIB "")
endif()
if (NOT PICOTLS_FUSION_LIB)
    # picotls-fusion solo existe en x86_64 con AES-NI; en arm64 (OrbStack) no se genera.
    set(PICOTLS_FUSION_LIB "")
endif()

if (HAVE_PICOQUIC)

include_directories(
    "${PICOQUIC_ROOT}/picoquic"
    "${PICOTLS_ROOT}/include"
)

# --- 2. Fuentes nuevas de la capa QUIC ---
set(QUIC_SOURCES
    src/quic_multipath_transport.cpp
    src/quic_multipath_receiver.cpp
    src/path_switch_input.cpp
    src/reorder_buffer.cpp
)

# --- 3. Ejecutable del emisor QUIC ---
add_executable(capture_quic
    capture_quic.cpp
    ${QUIC_SOURCES}
    src/packetizer.cpp
    src/priority_classifier.cpp
    src/nalu_parser.cpp
    src/ffmpeg_video_source.cpp
    src/packet_scheduler.cpp
    src/sender_metrics.cpp
    src/video_header.cpp
)
target_link_libraries(capture_quic
    ${PICOQUIC_CORE_LIB}
    ${PICOTLS_OPENSSL_LIB}
    ${PICOTLS_MINICRYPTO_LIB}
    ${PICOTLS_FUSION_LIB}
    ${PICOTLS_CORE_LIB}
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)
# --- 4. Ejecutable del receptor QUIC ---
add_executable(receiver_nalu_quic
    receiver_nalu_quic.cpp
    ${QUIC_SOURCES}
    src/video_header.cpp
    src/nalu_parser.cpp
    src/receiver_metrics.cpp
)
target_link_libraries(receiver_nalu_quic
    ${PICOQUIC_CORE_LIB}
    ${PICOTLS_OPENSSL_LIB}
    ${PICOTLS_MINICRYPTO_LIB}
    ${PICOTLS_FUSION_LIB}
    ${PICOTLS_CORE_LIB}
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
)
# --- 5. Flags de advertencia consistentes con el resto del proyecto ---
target_compile_options(capture_quic PRIVATE -Wall -std=c++17)
target_compile_options(receiver_nalu_quic PRIVATE -Wall -std=c++17)
endif() # HAVE_PICOQUIC

# --- Módem SDR ---
# OJO: liquid-dsp/ dentro de este repo está configurado para x86_64 con AVX
# (liquid-dsp/config.h: HAVE_AVX=1). En el nodo arm64 (OrbStack) hay que
# reconfigurarlo allí (./bootstrap.sh && ./configure) o instalar libliquid-dev.
find_library(LIBBLADERF_LIB NAMES bladeRF)
find_library(LIQUID_LIB NAMES liquid
             PATHS "${CMAKE_SOURCE_DIR}/liquid-dsp/build-install/lib" "${CMAKE_SOURCE_DIR}/liquid-dsp")
find_path(LIQUID_INCLUDE_DIR NAMES liquid/liquid.h
          PATHS "${CMAKE_SOURCE_DIR}/liquid-dsp/build-install/include")

if (LIBBLADERF_LIB AND LIQUID_LIB AND LIQUID_INCLUDE_DIR)
    add_executable(rf_modem rf_modem.cpp)
    target_include_directories(rf_modem PRIVATE "${LIQUID_INCLUDE_DIR}")
    target_link_libraries(rf_modem
        ${LIBBLADERF_LIB}
        ${LIQUID_LIB}
        Threads::Threads
    )
    target_compile_options(rf_modem PRIVATE -Wall -std=c++17)
else()
    message(WARNING "rf_modem omitido: libbladeRF='${LIBBLADERF_LIB}' "
                    "liquid='${LIQUID_LIB}' liquid.h='${LIQUID_INCLUDE_DIR}'")
endif()

