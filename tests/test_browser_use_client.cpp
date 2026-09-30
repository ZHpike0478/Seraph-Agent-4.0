#include "hermes/browser_use_client.hpp"
#include "hermes/http_request_client.hpp"
#include "test_support.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace {

class FakeBrowserHttpClient final : public hermes::IHttpRequestClient {
public:
    hermes::HttpResult request(std::string_view method, std::string_view url,
                               const std::vector<std::string>& headers,
                               std::string_view body) override {
        last_method = method;
        last_url = url;
        last_headers = headers;
        last_body = body;
        return response;
    }

    hermes::HttpResult response{
        200, R"({"ok":true,"result":{"tabs":[]}})"};
    std::string last_method;
    std::string last_url;
    std::vector<std::string> last_headers;
    std::string last_body;
};

} // namespace

HERMES_TEST(browser_use_client_sends_account_scoped_request) {
    FakeBrowserHttpClient http;
    hermes::BrowserUseClient client(
        http, "http://host.docker.internal:9451",
        "test-browser-bridge-token-0123456789abcdef");
    const nlohmann::json request{{"operation", "list-tabs"},
                                 {"arguments", nlohmann::json::object()}};
    const auto response = client.invoke("42", request);

    HERMES_REQUIRE_EQ(http.last_method, "POST");
    HERMES_REQUIRE_EQ(
        http.last_url, "http://host.docker.internal:9451/v1/browser/invoke");
    HERMES_REQUIRE_EQ(http.last_headers.size(), 2U);
    HERMES_REQUIRE_EQ(
        http.last_headers[0],
        "Authorization: Bearer test-browser-bridge-token-0123456789abcdef");
    const auto body = nlohmann::json::parse(http.last_body);
    HERMES_REQUIRE_EQ(body["account_id"], "42");
    HERMES_REQUIRE_EQ(body["operation"], "list-tabs");
    HERMES_REQUIRE(response["tabs"].is_array());
}

HERMES_TEST(browser_use_client_rejects_bad_configuration_and_unknown_operations) {
    FakeBrowserHttpClient http;
    bool rejected_token = false;
    try {
        static_cast<void>(hermes::BrowserUseClient(
            http, "http://host.docker.internal:9451", "replace-with-token"));
    } catch (const std::invalid_argument&) {
        rejected_token = true;
    }
    HERMES_REQUIRE(rejected_token);

    hermes::BrowserUseClient client(
        http, "http://host.docker.internal:9451",
        "test-browser-bridge-token-0123456789abcdef");
    bool rejected_operation = false;
    try {
        static_cast<void>(client.invoke(
            "42", nlohmann::json{{"operation", "run-command"},
                                 {"arguments", nlohmann::json::object()}}));
    } catch (const std::invalid_argument&) {
        rejected_operation = true;
    }
    HERMES_REQUIRE(rejected_operation);

    bool rejected_account = false;
    try {
        static_cast<void>(client.invoke(
            "../42", nlohmann::json{{"operation", "list-tabs"},
                                    {"arguments", nlohmann::json::object()}}));
    } catch (const std::invalid_argument&) {
        rejected_account = true;
    }
    HERMES_REQUIRE(rejected_account);
}

HERMES_TEST(browser_use_client_surfaces_bridge_errors) {
    FakeBrowserHttpClient http;
    hermes::BrowserUseClient client(
        http, "http://host.docker.internal:9451",
        "test-browser-bridge-token-0123456789abcdef");
    http.response = {
        400, R"({"ok":false,"error":"private network destinations are blocked"})"};
    bool surfaced = false;
    try {
        static_cast<void>(client.invoke(
            "42", nlohmann::json{{"operation", "open-url"},
                                 {"arguments", {{"url", "http://127.0.0.1"}}}}));
    } catch (const std::runtime_error& error) {
        surfaced = std::string(error.what()).find("private network") !=
                   std::string::npos;
    }
    HERMES_REQUIRE(surfaced);
}
