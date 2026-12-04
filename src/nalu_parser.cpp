#include "nalu_parser.h"

namespace {
    // START_CODE_3 = 00 00 01
    // START_CODE_4 = 00 00 00 01
    inline bool is_start_code_4(const ByteBuffer& data, size_t i) {
        return data[i] == 0x00 && data[i+1] == 0x00 && data[i+2] == 0x00 && data[i+3] == 0x01;
    }
    inline bool is_start_code_3(const ByteBuffer& data, size_t i) {
        return data[i] == 0x00 && data[i+1] == 0x00 && data[i+2] == 0x01;
    }
}

std::vector<std::pair<size_t, int>> recover_start_positions(const ByteBuffer& data) {
    std::vector<std::pair<size_t, int>> positions;
    const size_t n = data.size();
    if (n < 3) {
        return positions; // Equivalente a que el rango en Python quede vacío
    }

    size_t i = 0;
    while (i < n - 3) {
        if (is_start_code_4(data, i)) {
            positions.emplace_back(i, 4);
            i += 4;
        } else if (is_start_code_3(data, i)) {
            positions.emplace_back(i, 3);
            i += 3;
        } else {
            i += 1;
        }
    }
    return positions;
}

std::vector<ByteBuffer> extract_nalus(const ByteBuffer& data) {
    std::vector<ByteBuffer> nal_units;
    auto starts = recover_start_positions(data);
    if (starts.empty()) {
        return nal_units;
    }

    for (size_t idx = 0; idx < starts.size(); ++idx) {
        size_t start_pos = starts[idx].first;
        int start_len = starts[idx].second;
        size_t nalu_start = start_pos + static_cast<size_t>(start_len);

        size_t end_nalu = (idx + 1 < starts.size()) ? starts[idx + 1].first : data.size();

        nal_units.emplace_back(data.begin() + nalu_start, data.begin() + end_nalu);
    }
    return nal_units;
}

std::pair<std::vector<ByteBuffer>, size_t> extract_nalus_chunk(const ByteBuffer& data) {
    size_t remaining_buffer = data.size();
    auto starts = recover_start_positions(data);
    bool isEnd = false;
    std::vector<ByteBuffer> nal_units;

    if (starts.empty()) {
        return {nal_units, remaining_buffer};
    }
    if (starts.size() < 2) {
        // Asegurar que al menos 1 NALU exista, si no, regresa todo para obtener más
        return {nal_units, remaining_buffer};
    }

    for (size_t idx = 0; idx < starts.size(); ++idx) {
        size_t start_pos = starts[idx].first;
        int start_len = starts[idx].second;
        size_t nalu_start = start_pos + static_cast<size_t>(start_len);

        size_t end_nalu;
        if (idx + 1 < starts.size()) {
            end_nalu = starts[idx + 1].first;
        } else {
            end_nalu = data.size();
            isEnd = true;
        }

        ByteBuffer nalu(data.begin() + nalu_start, data.begin() + end_nalu);

        if (!isEnd) {
            nal_units.push_back(std::move(nalu));
        } else {
            // El último NALU no se obtiene por seguridad (puede estar incompleto)
            remaining_buffer = nalu.size() + static_cast<size_t>(start_len);
        }
    }
    return {nal_units, remaining_buffer};
}

int nalu_type(const ByteBuffer& nalu) {
    if (nalu.empty()) {
        return 0;
    }
    return nalu[0] & 0x1F;
}

std::string nalu_type_name(int nal_type) {
    switch (nal_type) {
        case 1: return "non-IDR slice";
        case 5: return "IDR slice";
        case 6: return "SEI";
        case 7: return "SPS";
        case 8: return "PPS";
        default: return "otro";
    }
}
