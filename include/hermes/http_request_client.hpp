#pragma once

#include <chrono>
#include <string>
#include <string_view>
#include <vector>

namespace hermes {

struct HttpResult {
    long status_code;
    std::string body;
};

class IHttpRequestClient {
public:
    virtual ~IHttpRequestClient() = default;
    virtual HttpResult request(std::string_view method, std::string_view url,
                               const std::vector<std::string>& headers,
                               std::string_view body = {}) = 0;
    virtual HttpResult request_with_timeout(
        std::string_view method, std::string_view url,
        const std::vector<std::string>& headers, std::string_view body,
        std::chrono::seconds timeout) {
        static_cast<void>(timeout);
        return request(method, url, headers, body);
    }
};

} // namespace hermes
