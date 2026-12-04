#pragma once
#include <cstdint>
#include <vector>
#include "priority_classifier.h"
#include "nalu_parser.h"

// Traducción de packetizer.py

struct NALUPacket {
    uint32_t packet_sequence;   // Secuencia global, no se reinicia
    uint32_t nalu_id;           // Id de una NALU
    uint16_t fragment_index;    // Fragmento actual
    uint16_t fragment_count;    // Total de fragmentos de esa NALU
    uint8_t  nal_type;          // Tipo de NALU en formato numérico
    Priority priority;          // Prioridad de la NALU
    uint64_t timestamp_ns;      // Tiempo en el que fue obtenida la NALU
    ByteBuffer payload;         // Contenido del fragmento
};

class Paketizer {
public:
    Paketizer();

    // Recibe una NALU completa y la rompe en fragmentos <= SIZE_MAX_PACKET
    std::vector<NALUPacket> packetize(const ByteBuffer& nalu, int nal_type, Priority priority);

private:
    uint32_t packet_sequence_;
    uint32_t nalu_id_;
};

// Bandera para indicar inicio/paquete intermedio de un paquete segmentado (uso legado, opcional)
// Flag = 0 -> paquete no segmentado
// Flag = 1 -> inicio de paquete segmentado
// Flag = 2 -> paquete segmentado intermedio
// Flag = 3 -> final de paquete segmentado
// Flag = 4 -> fin de la transmisión
int update_flag(int flag);
