#pragma once

#include "hermes/http_request_client.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <string_view>

namespace hermes {

class ComputerUseClient {
public:
    ComputerUseClient(IHttpRequestClient& http, std::string endpoint,
                      std::string bearer_token);

    [[nodiscard]] nlohmann::json invoke(const nlohmann::json& request) const;

private:
    IHttpRequestClient& http_;
    std::string endpoint_;
    std::string bearer_token_;
};

} // namespace hermes
