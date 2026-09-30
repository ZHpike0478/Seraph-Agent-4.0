#include "hermes/computer_use_client.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

constexpr std::array<std::string_view, 13> kOperations{
    "list-apps",          "list-windows", "get-app-state",
    "click",              "perform-secondary-action",
    "set-value",          "type-text",    "press-key",
    "hotkey",              "paste-text",   "scroll", "drag",
    "restore-window"};

bool has_control_character(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch < 0x20U || ch == 0x7fU;
    });
}

bool allowed_http_host(std::string_view url) {
    constexpr std::string_view http = "http://";
    constexpr std::string_view https = "https://";
    const std::string_view scheme = url.starts_with(https) ? https : http;
    if (!url.starts_with(scheme)) {
        return false;
    }
    const std::string_view authority = url.substr(scheme.size());
    const std::size_t end = authority.find_first_of(":/?#");
    const std::string_view host = authority.substr(0, end);
    if (host.empty() || host.find('@') != std::string_view::npos) {
        return false;
    }
    return scheme == https || host == "localhost" || host == "127.0.0.1" ||
           host == "host.docker.internal";
}

} // namespace

ComputerUseClient::ComputerUseClient(IHttpRequestClient& http,
                                     std::string endpoint,
                                     std::string bearer_token)
    : http_(http),
      endpoint_(std::move(endpoint)),
      bearer_token_(std::move(bearer_token)) {
    while (!endpoint_.empty() && endpoint_.back() == '/') {
        endpoint_.pop_back();
    }
    if (!allowed_http_host(endpoint_) || has_control_character(endpoint_) ||
        endpoint_.find_first_of("?#") != std::string::npos) {
        throw std::invalid_argument(
            "computer bridge URL must use HTTPS or a supported local HTTP host");
    }
    if (bearer_token_.size() < 32U || has_control_character(bearer_token_)) {
        throw std::invalid_argument(
            "computer bridge token must contain at least 32 characters");
    }
    if (bearer_token_.starts_with("replace-with-")) {
        throw std::invalid_argument(
            "replace the example computer bridge token with a random secret");
    }
}

nlohmann::json ComputerUseClient::invoke(const nlohmann::json& request) const {
    if (!request.is_object() || request.size() != 2U ||
        !request.contains("operation") || !request["operation"].is_string() ||
        !request.contains("arguments") || !request["arguments"].is_object()) {
        throw std::invalid_argument("computer bridge request is malformed");
    }
    const std::string operation = request["operation"].get<std::string>();
    if (std::find(kOperations.begin(), kOperations.end(), operation) ==
        kOperations.end()) {
        throw std::invalid_argument("unsupported computer operation");
    }

    const std::vector<std::string> headers{
        "Authorization: Bearer " + bearer_token_,
        "Content-Type: application/json"};
    const HttpResult response = http_.request_with_timeout(
        "POST", endpoint_ + "/v1/computer/invoke", headers, request.dump(),
        std::chrono::seconds(35));
    nlohmann::json body;
    try {
        body = nlohmann::json::parse(response.body);
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error("computer bridge returned invalid JSON");
    }
    if (response.status_code != 200 || !body.is_object() ||
        !body.value("ok", false)) {
        const std::string message =
            body.is_object() && body.contains("error") &&
                    body["error"].is_string()
                ? body["error"].get<std::string>()
                : "computer bridge request failed";
        throw std::runtime_error(message);
    }
    if (!body.contains("result")) {
        throw std::runtime_error("computer bridge response omitted its result");
    }
    return body["result"];
}

} // namespace hermes
