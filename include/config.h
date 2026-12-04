#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Configuración general del protocolo de transmisión de video.
// Traducción directa de config.py

namespace config {

    // Configuración de ejecución
    constexpr bool DEBUG = false;

    // Configuración de ffmpeg_video_source
    constexpr size_t LECTURE_SIZE = 4096;

    // Codificación H.264 (ffmpeg_video_source.cpp). Dimensionado para el enlace
    // OFDM M=64, QPSK, Hamming(12,8) a 2 Msps: ~1.15 Mbps de goodput de video
    // con el aire al 100 %. Se apunta a <= ~55 % de ocupación para dejar sitio
    // a ráfagas de IDR, cabeceras QUIC y pérdidas por CRC.
    constexpr int VIDEO_BITRATE_KBPS = 600;
    // Buffer VBV: acota el tamaño de una IDR a ~VBV kbit (~22 datagramas,
    // ~180 ms de aire). Antes (bitrate/2) una IDR podía ocupar >250 ms y hacía
    // caducar (MAX_AGE_NORMAL_MS) los P que venían detrás.
    constexpr int VIDEO_VBV_KBITS    = 200;
    constexpr int VIDEO_WIDTH        = 640;   // alto: proporcional (scale=W:-2)
    constexpr int VIDEO_FPS          = 15;
    constexpr int VIDEO_GOP_FRAMES   = 30;    // 1 IDR cada 2 s

    // Configuración para UDP transport
    constexpr char SERVER_IP[] = "127.0.0.1";
    constexpr uint16_t SERVER_PORT = 65432;

    // VideoHeader (ver video_header.h): 4+4+2+2+1+1+8+2 = 24 bytes
    constexpr size_t REAL_HEADER_SIZE = 24;
    constexpr size_t UDP_SAFE_PAYLOAD = 1200;
    constexpr size_t SIZE_MAX_PACKET = UDP_SAFE_PAYLOAD - REAL_HEADER_SIZE;

    // Configuración de la prioridad de paquetes
    const std::vector<int> CRITICAL_VALUES = {7, 8};   // SPS, PPS
    const std::vector<int> HIGH_VALUES     = {5};      // IDR slice
    const std::vector<int> NORMAL_VALUES   = {1};      // non-IDR slice
    const std::vector<int> LOW_VALUES      = {6};      // SEI

} // namespace config
