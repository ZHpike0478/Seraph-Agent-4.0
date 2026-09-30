#pragma once

#include <nlohmann/json.hpp>

namespace hermes {

class OrcaComputerProvider {
public:
    [[nodiscard]] nlohmann::json invoke(
        const nlohmann::json& request) const;
};

} // namespace hermes
