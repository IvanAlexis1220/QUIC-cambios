#pragma once
#include "packetizer.h"

// Traducción de transport.py (interfaz abstracta)
// Esta es la interfaz que en el futuro también implementará el transporte
// QUIC multipath (envolviendo la capa C de picoquic).

class Transport {
public:
    virtual ~Transport() = default;
    virtual int send_packet(const NALUPacket& packet) = 0;
    virtual void close() = 0;
};
