#include "hermes/computer_use_client.hpp"
#include "hermes/http_request_client.hpp"
#include "test_support.hpp"

#include <stdexcept>
#include <string>
#include <vector>

namespace {

class FakeHttpRequestClient final : public hermes::IHttpRequestClient {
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
        200, R"({"ok":true,"result":{"ok":true,"result":{"apps":[]}}})"};
    std::string last_method;
    std::string last_url;
    std::vector<std::string> last_headers;
    std::string last_body;
};

} // namespace

HERMES_TEST(computer_use_client_sends_authenticated_request_and_returns_result) {
    FakeHttpRequestClient http;
    hermes::ComputerUseClient client(
        http, "http://host.docker.internal:9450",
        "test-computer-bridge-token-0123456789abcdef");
    const nlohmann::json request{{"operation", "list-apps"},
                                 {"arguments", nlohmann::json::object()}};

    const nlohmann::json response = client.invoke(request);
    HERMES_REQUIRE_EQ(http.last_method, "POST");
    HERMES_REQUIRE_EQ(
        http.last_url, "http://host.docker.internal:9450/v1/computer/invoke");
    HERMES_REQUIRE_EQ(http.last_headers.size(), 2U);
    HERMES_REQUIRE_EQ(
        http.last_headers[0],
        "Authorization: Bearer test-computer-bridge-token-0123456789abcdef");
    HERMES_REQUIRE_EQ(http.last_headers[1],
                      "Content-Type: application/json");
    HERMES_REQUIRE_EQ(nlohmann::json::parse(http.last_body), request);
    HERMES_REQUIRE(response["result"]["apps"].is_array());
}

HERMES_TEST(computer_use_client_rejects_invalid_bridge_configuration) {
    FakeHttpRequestClient http;
    bool rejected_url = false;
    try {
        static_cast<void>(
            hermes::ComputerUseClient(http, "file:///tmp/bridge", "secret"));
    } catch (const std::invalid_argument&) {
        rejected_url = true;
    }
    HERMES_REQUIRE(rejected_url);

    bool rejected_token = false;
    try {
        static_cast<void>(hermes::ComputerUseClient(
            http, "http://host.docker.internal:9450", "token\r\nInjected: yes"));
    } catch (const std::invalid_argument&) {
        rejected_token = true;
    }
    HERMES_REQUIRE(rejected_token);

    bool rejected_empty_https_host = false;
    try {
        static_cast<void>(hermes::ComputerUseClient(
            http, "https://", "test-computer-bridge-token-0123456789abcdef"));
    } catch (const std::invalid_argument&) {
        rejected_empty_https_host = true;
    }
    HERMES_REQUIRE(rejected_empty_https_host);
}

HERMES_TEST(computer_use_client_surfaces_bridge_failures) {
    FakeHttpRequestClient http;
    hermes::ComputerUseClient client(
        http, "http://host.docker.internal:9450",
        "test-computer-bridge-token-0123456789abcdef");
    const nlohmann::json request{{"operation", "list-apps"},
                                 {"arguments", nlohmann::json::object()}};
    http.response = {503, R"({"ok":false,"error":"computer runtime unavailable"})"};
    bool surfaced = false;
    try {
        static_cast<void>(client.invoke(request));
    } catch (const std::runtime_error& error) {
        surfaced = std::string(error.what()).find("computer runtime unavailable") !=
                   std::string::npos;
    }
    HERMES_REQUIRE(surfaced);

    bool unsupported_rejected = false;
    try {
        static_cast<void>(client.invoke(
            nlohmann::json{{"operation", "run-command"},
                           {"arguments", nlohmann::json::object()}}));
    } catch (const std::invalid_argument&) {
        unsupported_rejected = true;
    }
    HERMES_REQUIRE(unsupported_rejected);
}
