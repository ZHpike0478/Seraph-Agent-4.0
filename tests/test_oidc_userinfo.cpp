#include "hermes/oidc_userinfo.hpp"
#include "test_support.hpp"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

class FakeRequestClient final : public hermes::IHttpRequestClient {
public:
    hermes::HttpResult request(std::string_view method, std::string_view url,
                               const std::vector<std::string>& headers,
                               std::string_view) override {
        calls.emplace_back(std::string(method), std::string(url), headers);
        if (url == "https://issuer.test/.well-known/openid-configuration") {
            return hermes::HttpResult{
                200,
                R"({"issuer":"https://issuer.test/","userinfo_endpoint":"https://issuer.test/userinfo"})"};
        }
        return hermes::HttpResult{userinfo_status, userinfo_body};
    }

    struct Call {
        std::string method;
        std::string url;
        std::vector<std::string> headers;
    };

    std::vector<Call> calls;
    long userinfo_status{200};
    std::string userinfo_body{
        R"({"sub":"account-123","email":"USER@example.test","email_verified":true})"};
};

} // namespace

HERMES_TEST(oidc_userinfo_requires_verified_identity_over_https) {
    auto client = std::make_shared<FakeRequestClient>();
    hermes::OidcUserInfo oidc(client, "https://issuer.test/");

    const std::string email = oidc.verified_email("trusted-access-token");

    HERMES_REQUIRE_EQ(email, "user@example.test");
    HERMES_REQUIRE_EQ(client->calls.size(), 2U);
    HERMES_REQUIRE_EQ(client->calls[1].url, "https://issuer.test/userinfo");
    HERMES_REQUIRE_EQ(client->calls[1].headers[1],
                      "Authorization: Bearer trusted-access-token");
}

HERMES_TEST(oidc_userinfo_rejects_unverified_email_and_invalid_access_token) {
    auto client = std::make_shared<FakeRequestClient>();
    hermes::OidcUserInfo oidc(client, "https://issuer.test");
    client->userinfo_body =
        R"({"sub":"account-123","email":"user@example.test","email_verified":false})";

    bool unverified_rejected = false;
    bool malformed_token_rejected = false;
    try {
        static_cast<void>(oidc.verified_email("trusted-access-token"));
    } catch (const std::invalid_argument&) {
        unverified_rejected = true;
    }
    try {
        static_cast<void>(oidc.verified_email("token with spaces"));
    } catch (const std::invalid_argument&) {
        malformed_token_rejected = true;
    }

    HERMES_REQUIRE(unverified_rejected);
    HERMES_REQUIRE(malformed_token_rejected);
}

HERMES_TEST(oidc_userinfo_rejects_http_and_issuer_mismatch) {
    auto client = std::make_shared<FakeRequestClient>();
    bool http_rejected = false;
    try {
        hermes::OidcUserInfo oidc(client, "http://issuer.test");
    } catch (const std::invalid_argument&) {
        http_rejected = true;
    }

    class MismatchClient final : public hermes::IHttpRequestClient {
    public:
        hermes::HttpResult request(std::string_view, std::string_view,
                                   const std::vector<std::string>&,
                                   std::string_view) override {
            return {200,
                    R"({"issuer":"https://attacker.test","userinfo_endpoint":"https://issuer.test/userinfo"})"};
        }
    };
    bool mismatch_rejected = false;
    try {
        auto mismatch = std::make_shared<MismatchClient>();
        hermes::OidcUserInfo oidc(mismatch, "https://issuer.test");
    } catch (const std::runtime_error&) {
        mismatch_rejected = true;
    }

    HERMES_REQUIRE(http_rejected);
    HERMES_REQUIRE(mismatch_rejected);
}
