#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include <utility>

// Traducción de nalu_parser.py

using ByteBuffer = std::vector<uint8_t>;

// Encuentra las posiciones (offset, longitud_start_code) de cada start code 0x000001 / 0x00000001
std::vector<std::pair<size_t, int>> recover_start_positions(const ByteBuffer& data);

// Extrae todas las NALUs de un buffer completo (uso offline / debug)
std::vector<ByteBuffer> extract_nalus(const ByteBuffer& data);

// Extrae NALUs completas de un chunk en streaming.
// Devuelve (nalus_completas, bytes_restantes_del_buffer_a_conservar)
std::pair<std::vector<ByteBuffer>, size_t> extract_nalus_chunk(const ByteBuffer& data);

// Extrae el tipo de NALU (5 bits bajos del primer byte)
int nalu_type(const ByteBuffer& nalu);

// Nombre legible del tipo de NALU
std::string nalu_type_name(int nal_type);
