#include "hermes/browser_use_client.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

constexpr std::array<std::string_view, 6> kOperations{
    "list-tabs", "get-page-state", "open-url", "click", "fill", "press-key"};
constexpr std::string_view kScrollOperation = "scroll";

bool contains_control(std::string_view value) {
    return std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return ch < 0x20U || ch == 0x7fU;
    });
}

bool valid_bridge_endpoint(std::string_view url) {
    constexpr std::string_view http = "http://";
    constexpr std::string_view https = "https://";
    const std::string_view scheme = url.starts_with(https) ? https : http;
    if (!url.starts_with(scheme)) return false;
    const std::string_view authority = url.substr(scheme.size());
    const auto end = authority.find_first_of(":/?#");
    const std::string_view host = authority.substr(0, end);
    if (host.empty() || host.find('@') != std::string_view::npos ||
        authority.find('#') != std::string_view::npos) {
        return false;
    }
    return scheme == https || host == "localhost" ||
           host == "127.0.0.1" || host == "host.docker.internal";
}

} // namespace

BrowserUseClient::BrowserUseClient(IHttpRequestClient& http,
                                   std::string endpoint,
                                   std::string bearer_token)
    : http_(http),
      endpoint_(std::move(endpoint)),
      bearer_token_(std::move(bearer_token)) {
    while (!endpoint_.empty() && endpoint_.back() == '/') {
        endpoint_.pop_back();
    }
    if (!valid_bridge_endpoint(endpoint_) || contains_control(endpoint_) ||
        endpoint_.find_first_of("?#") != std::string::npos) {
        throw std::invalid_argument(
            "browser bridge URL must use HTTPS or a supported local HTTP host");
    }
    if (bearer_token_.size() < 32U || contains_control(bearer_token_) ||
        bearer_token_.starts_with("replace-with-")) {
        throw std::invalid_argument(
            "browser bridge token must be a random value of at least 32 characters");
    }
}

nlohmann::json BrowserUseClient::invoke(
    std::string account_id, const nlohmann::json& request) const {
    if (account_id.empty() || account_id.size() > 12U ||
        !std::all_of(account_id.begin(), account_id.end(),
                     [](unsigned char ch) { return ch >= '0' && ch <= '9'; }) ||
        !request.is_object() || request.size() != 2U ||
        !request.contains("operation") || !request["operation"].is_string() ||
        !request.contains("arguments") || !request["arguments"].is_object()) {
        throw std::invalid_argument("browser bridge request is malformed");
    }
    const std::string operation = request["operation"].get<std::string>();
    if (operation != kScrollOperation &&
        std::find(kOperations.begin(), kOperations.end(), operation) ==
            kOperations.end()) {
        throw std::invalid_argument("unsupported browser operation");
    }
    nlohmann::json body = request;
    body["account_id"] = std::move(account_id);
    const std::vector<std::string> headers{
        "Authorization: Bearer " + bearer_token_,
        "Content-Type: application/json"};
    const HttpResult response = http_.request_with_timeout(
        "POST", endpoint_ + "/v1/browser/invoke", headers, body.dump(),
        std::chrono::seconds(30));
    nlohmann::json decoded;
    try {
        decoded = nlohmann::json::parse(response.body);
    } catch (const nlohmann::json::exception&) {
        throw std::runtime_error("browser bridge returned invalid JSON");
    }
    if (response.status_code != 200 || !decoded.is_object() ||
        !decoded.value("ok", false)) {
        const std::string message =
            decoded.is_object() && decoded.contains("error") &&
                    decoded["error"].is_string()
                ? decoded["error"].get<std::string>()
                : "browser bridge request failed";
        throw std::runtime_error(message);
    }
    if (!decoded.contains("result")) {
        throw std::runtime_error("browser bridge response omitted its result");
    }
    return decoded["result"];
}

} // namespace hermes
