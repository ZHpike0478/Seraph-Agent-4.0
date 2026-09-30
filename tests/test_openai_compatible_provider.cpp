#include "hermes/openai_compatible_provider.hpp"
#include "test_support.hpp"

#include <stdexcept>
#include <string>
#include <string_view>
#include <algorithm>
#include <utility>
#include <vector>

namespace {

class FakeHttpClient final : public hermes::IHttpClient {
public:
    explicit FakeHttpClient(std::vector<std::string> chunks, long status = 200)
        : chunks_(std::move(chunks)),
          status_(status) {}

    hermes::HttpResponse post_stream(
        std::string_view url, const std::vector<std::string>& headers,
        std::string_view body,
        const std::function<void(std::string_view)>& on_chunk) override {
        url_ = std::string(url);
        headers_ = headers;
        body_ = std::string(body);
        for (const std::string& chunk : chunks_) {
            on_chunk(chunk);
        }
        return hermes::HttpResponse{status_};
    }

    std::string url_;
    std::vector<std::string> headers_;
    std::string body_;

private:
    std::vector<std::string> chunks_;
    long status_;
};

class FakeRequestClient final : public hermes::IHttpRequestClient {
public:
    explicit FakeRequestClient(std::string response, long status = 200)
        : response_(std::move(response)), status_(status) {}
    hermes::HttpResult request(
        std::string_view method, std::string_view url,
        const std::vector<std::string>& headers,
        std::string_view body) override {
        method_ = std::string(method);
        url_ = std::string(url);
        headers_ = headers;
        body_ = std::string(body);
        return hermes::HttpResult{status_, response_};
    }

    std::string method_;
    std::string url_;
    std::vector<std::string> headers_;
    std::string body_;

private:
    std::string response_;
    long status_;
};

} // namespace

HERMES_TEST(provider_sends_openai_request_and_streams_response) {
    auto client = std::make_shared<FakeHttpClient>(
        std::vector<std::string>{
            "data: {\"choices\":[{\"delta\":{\"content\":\"Hello\"}}]}\n\n",
            "data: [DONE]\n\n"});
    hermes::OpenAICompatibleProvider provider(
        client, "https://provider.test/v1/", "test-model", "test-secret");
    const std::vector<hermes::ChatMessage> messages{{"user", "Say hello"}};
    std::string streamed;

    const std::string response = provider.stream(
        messages, [&streamed](std::string_view token) { streamed += token; });

    HERMES_REQUIRE_EQ(response, "Hello");
    HERMES_REQUIRE_EQ(streamed, "Hello");
    HERMES_REQUIRE_EQ(client->url_, "https://provider.test/v1/chat/completions");
    HERMES_REQUIRE(client->body_.find("\"model\":\"test-model\"") != std::string::npos);
    HERMES_REQUIRE(client->body_.find("\"stream\":true") != std::string::npos);
    HERMES_REQUIRE(client->body_.find("Say hello") != std::string::npos);
    const bool has_authorization = std::any_of(
        client->headers_.begin(), client->headers_.end(), [](const std::string& header) {
            return header.find("Bearer test-secret") != std::string::npos;
        });
    HERMES_REQUIRE(has_authorization);
}

HERMES_TEST(provider_surfaces_http_failures_without_leaking_request_headers) {
    auto client = std::make_shared<FakeHttpClient>(std::vector<std::string>{}, 401);
    hermes::OpenAICompatibleProvider provider(
        client, "https://provider.test/v1", "test-model", "never-print-this");
    bool failed = false;

    try {
        static_cast<void>(provider.stream({{"user", "hello"}}, [](std::string_view) {}));
    } catch (const std::runtime_error& error) {
        failed = true;
        HERMES_REQUIRE(std::string(error.what()).find("401") != std::string::npos);
        HERMES_REQUIRE(
            std::string(error.what()).find("never-print-this") == std::string::npos);
    }

    HERMES_REQUIRE(failed);
}

HERMES_TEST(provider_rejects_api_keys_over_unencrypted_http) {
    auto client = std::make_shared<FakeHttpClient>(std::vector<std::string>{});
    bool failed = false;

    try {
        hermes::OpenAICompatibleProvider provider(
            client, "http://provider.test/v1", "test-model", "test-secret");
    } catch (const std::invalid_argument&) {
        failed = true;
    }

    HERMES_REQUIRE(failed);
}

HERMES_TEST(provider_requests_and_parses_registered_tool_calls) {
    auto client = std::make_shared<FakeHttpClient>(std::vector<std::string>{});
    hermes::OpenAICompatibleProvider provider(
        client, "https://provider.test/v1", "test-model", "test-secret");
    FakeRequestClient request_client(
        R"({"choices":[{"message":{"content":null,"tool_calls":[{"id":"call_1","type":"function","function":{"name":"rag.search","arguments":"{\"query\":\"hello\",\"limit\":2}"}}]}}]})");
    const hermes::ToolDefinition tool{
        "rag.search", "Search private/shared RAG", "rag:read",
        {"admin", "user"}, false, nlohmann::json{{"type", "object"}}};

    const auto completion = provider.complete_with_tools(
        request_client,
        {hermes::ProviderMessage{"user", "Find something", "", nullptr}},
        {tool});

    HERMES_REQUIRE_EQ(request_client.method_, "POST");
    HERMES_REQUIRE_EQ(request_client.url_,
                      "https://provider.test/v1/chat/completions");
    HERMES_REQUIRE(request_client.body_.find("\"stream\":false") !=
                   std::string::npos);
    HERMES_REQUIRE(request_client.body_.find("\"name\":\"rag.search\"") !=
                   std::string::npos);
    HERMES_REQUIRE_EQ(completion.content, "");
    HERMES_REQUIRE_EQ(completion.tool_calls.size(), 1U);
    HERMES_REQUIRE_EQ(completion.tool_calls[0].name, "rag.search");
    HERMES_REQUIRE_EQ(completion.tool_calls[0].arguments["query"], "hello");
    HERMES_REQUIRE_EQ(completion.tool_calls[0].arguments["limit"], 2);
}

HERMES_TEST(provider_rejects_non_object_tool_arguments) {
    auto client = std::make_shared<FakeHttpClient>(std::vector<std::string>{});
    hermes::OpenAICompatibleProvider provider(
        client, "https://provider.test/v1", "test-model", "");
    FakeRequestClient request_client(
        R"({"choices":[{"message":{"content":null,"tool_calls":[{"id":"call_1","type":"function","function":{"name":"rag.search","arguments":"[]"}}]}}]})");
    const hermes::ToolDefinition tool{
        "rag.search", "Search", "rag:read", {"user"}, false,
        nlohmann::json{{"type", "object"}}};
    bool rejected = false;
    try {
        static_cast<void>(provider.complete_with_tools(
            request_client,
            {hermes::ProviderMessage{"user", "Find", "", nullptr}}, {tool}));
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
}
