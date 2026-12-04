#pragma once
#include <cstdint>

// Traducción de priority_classifier.py

enum class Priority : uint8_t {
    CRITICAL = 0,
    HIGH = 1,
    NORMAL = 2,
    LOW = 3
};

Priority obtain_classification_nalu(int nal_type_int);
