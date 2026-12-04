#include "priority_classifier.h"
#include "config.h"
#include <algorithm>

Priority obtain_classification_nalu(int nal_type_int) {
    using namespace config;

    if (std::find(CRITICAL_VALUES.begin(), CRITICAL_VALUES.end(), nal_type_int) != CRITICAL_VALUES.end())
        return Priority::CRITICAL;
    if (std::find(HIGH_VALUES.begin(), HIGH_VALUES.end(), nal_type_int) != HIGH_VALUES.end())
        return Priority::HIGH;
    if (std::find(NORMAL_VALUES.begin(), NORMAL_VALUES.end(), nal_type_int) != NORMAL_VALUES.end())
        return Priority::NORMAL;
    if (std::find(LOW_VALUES.begin(), LOW_VALUES.end(), nal_type_int) != LOW_VALUES.end())
        return Priority::LOW;

    return Priority::NORMAL;
}
