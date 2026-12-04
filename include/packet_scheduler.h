#pragma once
#include <deque>
#include <vector>
#include <optional>
#include "packetizer.h"

// Traducción de packetScheduler.py
// Encargado de poner listas de prioridad para cada paquete, con el fin de que
// se envíen dependiendo de qué tan relevantes sean.

class PacketScheduler {
public:
    void enqueue(const std::vector<NALUPacket>& packets);
    std::optional<std::vector<NALUPacket>> dequeue();
    bool has_packets() const;

private:
    std::deque<std::vector<NALUPacket>> criticalQueue_;
    std::deque<std::vector<NALUPacket>> highQueue_;
    std::deque<std::vector<NALUPacket>> normalQueue_;
    std::deque<std::vector<NALUPacket>> lowQueue_;
};
