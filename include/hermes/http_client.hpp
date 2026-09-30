#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace hermes {

struct HttpResponse {
    long status_code;
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;
    virtual HttpResponse post_stream(
        std::string_view url, const std::vector<std::string>& headers,
        std::string_view body,
        const std::function<void(std::string_view)>& on_chunk) = 0;
};

} // namespace hermes
