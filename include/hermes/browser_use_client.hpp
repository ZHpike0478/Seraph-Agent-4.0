#pragma once

#include "hermes/http_request_client.hpp"

#include <nlohmann/json.hpp>

#include <string>

namespace hermes {

class BrowserUseClient {
public:
    BrowserUseClient(IHttpRequestClient& http, std::string endpoint,
                     std::string bearer_token);

    [[nodiscard]] nlohmann::json invoke(
        std::string account_id, const nlohmann::json& request) const;

private:
    IHttpRequestClient& http_;
    std::string endpoint_;
    std::string bearer_token_;
};

} // namespace hermes
