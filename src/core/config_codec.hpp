#pragma once

#include "core/config.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace tintide {

struct ConfigParseResult {
    bool ok = false;
    bool hasMissingCanonicalFields = false;
    AppConfig config{};
    std::string error;
    std::vector<std::string> warnings;
};

// Pure C++20 strict JSON parser & serializer for AppConfig (zero platform/third-party deps).
ConfigParseResult ParseConfigJson(std::string_view jsonText);
std::string SerializeConfigJson(const AppConfig& config);

} // namespace tintide
