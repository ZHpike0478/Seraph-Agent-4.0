#include "hermes/curl_http_client.hpp"
#include "hermes/llm_provider_store.hpp"
#include "hermes/openai_compatible_provider.hpp"
#include "hermes/session_store.hpp"
#include "hermes/server.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

struct Options {
    std::string session_id{"default"};
    std::filesystem::path database_path;
};

std::string environment_value(const char* name, std::string fallback = {}) {
    const char* value = std::getenv(name);
    return value == nullptr ? std::move(fallback) : std::string(value);
}

std::filesystem::path default_database_path() {
    std::string home = environment_value("USERPROFILE");
    if (home.empty()) {
        home = environment_value("HOME");
    }
    if (home.empty()) {
        throw std::runtime_error("set USERPROFILE or HOME to locate the session database");
    }
    return std::filesystem::path(home) / ".hermes-cpp" / "state.db";
}

Options parse_options(int argc, char* argv[]) {
    Options options;
    bool has_database_argument = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        if (argument == "--help") {
            std::cout << "Usage: hermes-cpp [--session ID] [--db PATH]\n";
            std::cout << "Environment: HERMES_DB_PATH, "
                         "HERMES_PROVIDER_ENCRYPTION_KEY\n";
            std::exit(0);
        }
        if (argument == "--version") {
            std::cout << "Seraph Agent 0.1.0 (hermes-cpp)\n";
            std::exit(0);
        }
        if (argument == "--session" || argument == "--db") {
            if (index + 1 >= argc) {
                throw std::invalid_argument(std::string(argument) + " requires a value");
            }
            const std::string value(argv[++index]);
            if (value.empty()) {
                throw std::invalid_argument(std::string(argument) + " must not be empty");
            }
            if (argument == "--session") {
                options.session_id = value;
            } else {
                options.database_path = value;
                has_database_argument = true;
            }
            continue;
        }
        throw std::invalid_argument("unknown argument: " + std::string(argument));
    }

    if (!has_database_argument) {
        const std::string database = environment_value("HERMES_DB_PATH");
        options.database_path =
            database.empty() ? default_database_path() : std::filesystem::path(database);
    }
    return options;
}

std::string trim(std::string_view value) {
    const std::size_t first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(" \t");
    return std::string(value.substr(first, last - first + 1U));
}

std::string make_session_id() {
    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    return "session-" + std::to_string(timestamp);
}

hermes::OpenAICompatibleProvider make_provider(
    const hermes::LlmProviderConfiguration& configuration, std::string model) {
    auto client = std::make_shared<hermes::CurlHttpClient>();
    return hermes::OpenAICompatibleProvider(
        std::move(client), configuration.base_url, std::move(model),
        configuration.api_key);
}

void print_help() {
    std::cout << "/help  show commands\n"
                 "/model [NAME]  show or change this session's model\n"
                 "/new [ID]  create and switch to a fresh session\n"
                 "/sessions  list saved sessions\n"
                 "/resume ID  switch to a saved session\n"
                 "/status  show this session and its model\n"
                 "/exit  leave the chat\n";
}

void run_chat(const Options& options) {
    if (!options.database_path.parent_path().empty()) {
        std::filesystem::create_directories(options.database_path.parent_path());
    }
    hermes::LlmProviderStore provider_store(
        options.database_path,
        environment_value("HERMES_PROVIDER_ENCRYPTION_KEY"));
    const auto provider_configuration = provider_store.active();
    if (!provider_configuration) {
        throw std::runtime_error(
            "configure an LLM provider in Seraph Agent Settings before using the CLI");
    }
    hermes::SessionStore store(options.database_path);
    std::string session_id = options.session_id;
    store.ensure_session(session_id, provider_configuration->model);

    std::cout << "Seraph Agent — session " << session_id
              << "\nType /help for commands; /exit to quit.\n";
    std::string input;
    while (std::cout << "> " && std::getline(std::cin, input)) {
        if (input == "/exit" || input == "/quit") {
            break;
        }
        if (input.empty()) {
            continue;
        }

        if (input.starts_with('/')) {
            const std::size_t separator = input.find_first_of(" \t");
            const std::string command =
                separator == std::string::npos ? input : input.substr(0, separator);
            const std::string argument =
                separator == std::string::npos ? "" : trim(input.substr(separator + 1U));
            if (command == "/help") {
                print_help();
            } else if (command == "/model") {
                if (argument.empty()) {
                    std::cout << "Current model: " << store.model_for(session_id) << '\n';
                } else {
                    store.set_model(session_id, argument);
                    std::cout << "Model set to " << argument << ".\n";
                }
            } else if (command == "/new") {
                const std::string requested_id =
                    argument.empty() ? make_session_id() : argument;
                if (store.session_exists(requested_id)) {
                    std::cout << "Session already exists: " << requested_id << '\n';
                    continue;
                }
                session_id = requested_id;
                store.ensure_session(session_id, provider_configuration->model);
                std::cout << "Session set to " << session_id << ".\n";
            } else if (command == "/sessions") {
                for (const hermes::SessionSummary& session : store.list_sessions()) {
                    std::cout << session.session_id << "  model=" << session.model
                              << "  messages=" << session.message_count;
                    if (session.session_id == session_id) {
                        std::cout << "  (current)";
                    }
                    std::cout << '\n';
                }
            } else if (command == "/resume") {
                if (argument.empty()) {
                    std::cout << "Usage: /resume ID\n";
                } else if (!store.session_exists(argument)) {
                    std::cout << "Session not found: " << argument << '\n';
                } else {
                    session_id = argument;
                    std::cout << "Resumed session " << session_id << ".\n";
                }
            } else if (command == "/status") {
                std::cout << "Session: " << session_id << '\n'
                          << "Model: " << store.model_for(session_id) << '\n';
            } else {
                std::cout << "Unknown command: " << command << '\n';
            }
            continue;
        }

        try {
            std::vector<hermes::ChatMessage> history = store.load(session_id);
            history.push_back(hermes::ChatMessage{"user", input});
            const auto provider =
                make_provider(*provider_configuration, store.model_for(session_id));
            const std::string answer = provider.stream(
                history, [](std::string_view token) {
                    std::cout << token << std::flush;
                });
            store.append_turn(session_id, input, answer);
            std::cout << '\n';
        } catch (const std::exception& error) {
            std::cout << "\nRequest failed: " << error.what() << '\n';
        }
    }
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == "serve") {
            return hermes::run_server(argc, argv);
        }
        const Options options = parse_options(argc, argv);
        run_chat(options);
    } catch (const std::exception& error) {
        std::cerr << "hermes-cpp: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
