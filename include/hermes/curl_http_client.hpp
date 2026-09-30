#pragma once

#include "hermes/http_client.hpp"
#include "hermes/http_request_client.hpp"

#include <chrono>

namespace hermes {

class CurlHttpClient final : public IHttpClient, public IHttpRequestClient {
public:
    HttpResponse post_stream(
        std::string_view url, const std::vector<std::string>& headers,
        std::string_view body,
        const std::function<void(std::string_view)>& on_chunk) override;

    HttpResult request(std::string_view method, std::string_view url,
                       const std::vector<std::string>& headers,
                       std::string_view body = {}) override;
    HttpResult request_with_timeout(
        std::string_view method, std::string_view url,
        const std::vector<std::string>& headers, std::string_view body,
        std::chrono::seconds timeout) override;
};

} // namespace hermes
