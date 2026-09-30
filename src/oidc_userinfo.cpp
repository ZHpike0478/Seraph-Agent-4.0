#include "hermes/oidc_userinfo.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string>
#include <utility>

namespace hermes {
namespace {

using Json = nlohmann::json;

std::string trim_trailing_slashes(std::string value) {
    while (!value.empty() && value.back() == '/') {
        value.pop_back();
    }
    return value;
}

std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

} // namespace

OidcUserInfo::OidcUserInfo(std::shared_ptr<IHttpRequestClient> client,
                           std::string issuer)
    : client_(std::move(client)), issuer_(trim_trailing_slashes(std::move(issuer))) {
    if (!client_ || !issuer_.starts_with("https://")) {
        throw std::invalid_argument("OIDC issuer must be an HTTPS URL");
    }
    const HttpResult response = client_->request(
        "GET", issuer_ + "/.well-known/openid-configuration",
        {{"Accept: application/json"}});
    if (response.status_code < 200 || response.status_code >= 300) {
        throw std::runtime_error("OIDC discovery returned HTTP " +
                                 std::to_string(response.status_code));
    }
    const Json metadata = Json::parse(response.body);
    if (!metadata.contains("issuer") || !metadata["issuer"].is_string() ||
        !metadata.contains("userinfo_endpoint") ||
        !metadata["userinfo_endpoint"].is_string()) {
        throw std::runtime_error("OIDC discovery metadata is incomplete");
    }
    const std::string discovered_issuer =
        trim_trailing_slashes(metadata["issuer"].get<std::string>());
    const std::string userinfo = metadata["userinfo_endpoint"].get<std::string>();
    if (discovered_issuer != issuer_ || !userinfo.starts_with("https://")) {
        throw std::runtime_error("OIDC discovery issuer or userinfo URL is invalid");
    }
    userinfo_endpoint_ = userinfo;
}

std::string OidcUserInfo::verified_email(std::string_view access_token) const {
    if (access_token.empty() || access_token.size() > 8192U ||
        !std::all_of(access_token.begin(), access_token.end(), [](unsigned char ch) {
            return ch >= 0x21U && ch <= 0x7eU;
        })) {
        throw std::invalid_argument("OIDC access token is invalid");
    }
    const HttpResult response = client_->request(
        "GET", userinfo_endpoint_,
        {"Accept: application/json",
         "Authorization: Bearer " + std::string(access_token)});
    if (response.status_code == 401 || response.status_code == 403) {
        throw std::invalid_argument("OIDC access token is invalid");
    }
    if (response.status_code < 200 || response.status_code >= 300) {
        throw std::runtime_error("OIDC userinfo returned HTTP " +
                                 std::to_string(response.status_code));
    }
    const Json claims = Json::parse(response.body);
    if (!claims.contains("sub") || !claims["sub"].is_string() ||
        claims["sub"].get<std::string>().empty() ||
        !claims.contains("email") || !claims["email"].is_string() ||
        !claims.contains("email_verified") || !claims["email_verified"].is_boolean() ||
        !claims["email_verified"].get<bool>()) {
        throw std::invalid_argument("OIDC identity must have a verified email");
    }
    return lowercase(claims["email"].get<std::string>());
}

} // namespace hermes
