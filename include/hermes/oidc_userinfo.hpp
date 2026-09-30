#pragma once

#include "hermes/http_request_client.hpp"

#include <memory>
#include <string>
#include <string_view>

namespace hermes {

class OidcUserInfo {
public:
    OidcUserInfo(std::shared_ptr<IHttpRequestClient> client, std::string issuer);
    [[nodiscard]] std::string verified_email(std::string_view access_token) const;

private:
    std::shared_ptr<IHttpRequestClient> client_;
    std::string issuer_;
    std::string userinfo_endpoint_;
};

} // namespace hermes
