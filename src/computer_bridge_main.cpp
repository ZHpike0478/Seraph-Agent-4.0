#include "hermes/orca_computer_provider.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {

using Json = nlohmann::json;
constexpr int kDefaultPort = 9450;
constexpr std::size_t kMaximumRequestBytes = 32768U;

std::string environment_value(const char* name, std::string fallback = {}) {
    const char* value = std::getenv(name);
    return value == nullptr ? std::move(fallback) : std::string(value);
}

int port_from_environment() {
    const std::string value =
        environment_value("HERMES_COMPUTER_BRIDGE_PORT", "9450");
    int port = 0;
    const auto [end, error] =
        std::from_chars(value.data(), value.data() + value.size(), port);
    if (error != std::errc{} || end != value.data() + value.size() ||
        port < 1 || port > 65535) {
        throw std::invalid_argument(
            "HERMES_COMPUTER_BRIDGE_PORT must be in the range 1..65535");
    }
    return port;
}

bool constant_time_equal(std::string_view left, std::string_view right) {
    std::size_t difference = left.size() ^ right.size();
    const std::size_t maximum = std::max(left.size(), right.size());
    for (std::size_t index = 0U; index < maximum; ++index) {
        const unsigned char a =
            index < left.size() ? static_cast<unsigned char>(left[index]) : 0U;
        const unsigned char b =
            index < right.size() ? static_cast<unsigned char>(right[index]) : 0U;
        difference |= static_cast<std::size_t>(a ^ b);
    }
    return difference == 0U;
}

bool allowed_ipv4_source(std::string_view address) {
    if (address.starts_with("::ffff:")) {
        address.remove_prefix(7U);
    }
    if (address == "127.0.0.1" || address == "::1") {
        return true;
    }
    unsigned int octets[4]{};
    std::size_t start = 0U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        const std::size_t end = index == 3U ? address.size()
                                             : address.find('.', start);
        if (end == std::string_view::npos || end == start) {
            return false;
        }
        const auto [parsed_end, error] = std::from_chars(
            address.data() + start, address.data() + end, octets[index]);
        if (error != std::errc{} || parsed_end != address.data() + end ||
            octets[index] > 255U) {
            return false;
        }
        start = end + 1U;
    }
    return octets[0] == 172U && octets[1] >= 16U && octets[1] <= 31U;
}

void send_json(httplib::Response& response, int status, const Json& body) {
    response.status = status;
    response.set_content(body.dump(), "application/json; charset=utf-8");
    response.set_header("Cache-Control", "no-store");
    response.set_header("X-Content-Type-Options", "nosniff");
}

bool authorized(const httplib::Request& request, std::string_view token) {
    constexpr std::string_view prefix = "Bearer ";
    if (!allowed_ipv4_source(request.remote_addr)) {
        return false;
    }
    const std::string authorization = request.get_header_value("Authorization");
    return authorization.starts_with(prefix) &&
           constant_time_equal(authorization.substr(prefix.size()), token);
}

void configure_routes(httplib::Server& server, std::string token) {
    const auto operation_mutex = std::make_shared<std::mutex>();
    auto require_authorization =
        [token = std::move(token)](const httplib::Request& request,
                                   httplib::Response& response) {
            if (!allowed_ipv4_source(request.remote_addr)) {
                send_json(response, 403, Json{{"error", "source address denied"}});
                return false;
            }
            if (!authorized(request, token)) {
                send_json(response, 401, Json{{"error", "unauthorized"}});
                return false;
            }
            return true;
        };
    server.Get("/healthz",
               [require_authorization](const httplib::Request& request,
                                       httplib::Response& response) {
                   if (require_authorization(request, response)) {
                       send_json(response, 200, Json{{"status", "ok"}});
                   }
               });
    server.Post("/v1/computer/invoke",
                [require_authorization, operation_mutex](
                    const httplib::Request& request,
                    httplib::Response& response) {
                    if (!require_authorization(request, response)) {
                        return;
                    }
                    try {
                        const Json input = Json::parse(request.body);
                        const hermes::OrcaComputerProvider provider;
                        const std::lock_guard<std::mutex> lock(*operation_mutex);
                        send_json(response, 200,
                                  Json{{"ok", true}, {"result", provider.invoke(input)}});
                    } catch (const std::invalid_argument& error) {
                        send_json(response, 400, Json{{"ok", false},
                                                       {"error", error.what()}});
                    } catch (const std::exception& error) {
                        send_json(response, 502, Json{{"ok", false},
                                                       {"error", error.what()}});
                    }
                });
}

} // namespace

int main() {
    try {
        const std::string token =
            environment_value("HERMES_COMPUTER_BRIDGE_TOKEN");
        if (token.size() < 32U ||
            token.starts_with("replace-with-") ||
            std::any_of(token.begin(), token.end(), [](unsigned char ch) {
                return ch < 0x20U || ch == 0x7fU;
            })) {
            throw std::invalid_argument(
                "set HERMES_COMPUTER_BRIDGE_TOKEN to a random value of at least "
                "32 characters");
        }
        const int port = port_from_environment();
        httplib::Server server;
        server.set_payload_max_length(kMaximumRequestBytes);
        server.set_read_timeout(10, 0);
        server.set_write_timeout(35, 0);
        server.set_keep_alive_max_count(20);
        configure_routes(server, token);
        std::cout << "Seraph Computer Use bridge listening on private port "
                  << port << '\n';
        if (!server.listen("0.0.0.0", port)) {
            throw std::runtime_error("Computer Use bridge could not bind its port");
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Seraph Computer Use bridge failed: " << error.what() << '\n';
        return 1;
    }
}
