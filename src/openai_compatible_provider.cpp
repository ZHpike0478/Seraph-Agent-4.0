#include "hermes/openai_compatible_provider.hpp"

#include "hermes/sse_decoder.hpp"

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

using Json = nlohmann::json;

std::string make_endpoint(std::string base_url) {
    while (!base_url.empty() && base_url.back() == '/') {
        base_url.pop_back();
    }
    if (!base_url.starts_with("http://") && !base_url.starts_with("https://")) {
        throw std::invalid_argument("provider URL must use HTTP or HTTPS");
    }
    return base_url + "/chat/completions";
}

std::string make_request_body(const std::string& model,
                              const std::vector<ChatMessage>& messages) {
    Json encoded_messages = Json::array();
    for (const ChatMessage& message : messages) {
        encoded_messages.push_back(
            Json{{"role", message.role}, {"content", message.content}});
    }
    const Json request{{"model", model},
                       {"messages", std::move(encoded_messages)},
                       {"stream", true}};
    return request.dump();
}

std::string serialize_tool_request(
    const std::string& model, const std::vector<ProviderMessage>& messages,
    const std::vector<ToolDefinition>& tools) {
    Json encoded_messages = Json::array();
    for (const ProviderMessage& message : messages) {
        Json encoded{{"role", message.role}, {"content", message.content}};
        if (!message.tool_call_id.empty()) {
            encoded["tool_call_id"] = message.tool_call_id;
        }
        if (!message.tool_calls.is_null()) {
            encoded["tool_calls"] = message.tool_calls;
        }
        encoded_messages.push_back(std::move(encoded));
    }
    Json encoded_tools = Json::array();
    for (const ToolDefinition& tool : tools) {
        encoded_tools.push_back(
            Json{{"type", "function"},
                 {"function",
                  {{"name", tool.name},
                   {"description", tool.description},
                   {"parameters", tool.input_schema}}}});
    }
    return Json{{"model", model},
                {"messages", std::move(encoded_messages)},
                {"tools", std::move(encoded_tools)},
                {"tool_choice", "auto"},
                {"stream", false}}
        .dump();
}

std::string content_from_event(std::string_view event) {
    if (event == "[DONE]") {
        return {};
    }
    const Json parsed = Json::parse(event);
    if (parsed.contains("error")) {
        throw std::runtime_error("provider reported a streaming error");
    }
    if (!parsed.contains("choices") || !parsed["choices"].is_array() ||
        parsed["choices"].empty()) {
        return {};
    }
    const Json& choice = parsed["choices"].front();
    if (!choice.contains("delta") || !choice["delta"].is_object()) {
        return {};
    }
    const Json& delta = choice["delta"];
    if (!delta.contains("content") || !delta["content"].is_string()) {
        return {};
    }
    return delta["content"].get<std::string>();
}

} // namespace

OpenAICompatibleProvider::OpenAICompatibleProvider(
    std::shared_ptr<IHttpClient> http_client, std::string base_url,
    std::string model, std::string api_key)
    : http_client_(std::move(http_client)),
      base_url_(make_endpoint(std::move(base_url))),
      model_(std::move(model)),
      api_key_(std::move(api_key)) {
    if (!http_client_) {
        throw std::invalid_argument("HTTP client must not be null");
    }
    if (model_.empty()) {
        throw std::invalid_argument("model name must not be empty");
    }
    if (!api_key_.empty() && base_url_.starts_with("http://")) {
        throw std::invalid_argument("refusing to send an API key over unencrypted HTTP");
    }
}

std::string OpenAICompatibleProvider::stream(
    const std::vector<ChatMessage>& messages,
    const std::function<void(std::string_view)>& on_token) const {
    if (messages.empty() || !on_token) {
        throw std::invalid_argument("messages and token callback are required");
    }

    std::string response;
    SseDecoder decoder([&response, &on_token](std::string_view event) {
        const std::string content = content_from_event(event);
        if (!content.empty()) {
            response += content;
            on_token(content);
        }
    });

    std::vector<std::string> headers{
        "Content-Type: application/json",
        "Accept: text/event-stream"};
    if (!api_key_.empty()) {
        headers.push_back("Authorization: Bearer " + api_key_);
    }
    const HttpResponse http_response = http_client_->post_stream(
        base_url_, headers, make_request_body(model_, messages),
        [&decoder](std::string_view chunk) { decoder.feed(chunk); });
    decoder.finish();
    if (http_response.status_code < 200 || http_response.status_code >= 300) {
        throw std::runtime_error(
            "provider returned HTTP " + std::to_string(http_response.status_code));
    }
    return response;
}

ProviderCompletion OpenAICompatibleProvider::complete_with_tools(
    IHttpRequestClient& request_client,
    const std::vector<ProviderMessage>& messages,
    const std::vector<ToolDefinition>& tools) const {
    if (messages.empty() || tools.empty()) {
        throw std::invalid_argument("messages and available tools are required");
    }
    std::vector<std::string> headers{"Content-Type: application/json",
                                     "Accept: application/json"};
    if (!api_key_.empty()) {
        headers.push_back("Authorization: Bearer " + api_key_);
    }
    const HttpResult response = request_client.request(
        "POST", base_url_, headers,
        serialize_tool_request(model_, messages, tools));
    if (response.status_code < 200 || response.status_code >= 300) {
        throw std::runtime_error(
            "provider returned HTTP " + std::to_string(response.status_code));
    }
    Json parsed;
    try {
        parsed = Json::parse(response.body);
    } catch (const Json::exception&) {
        throw std::runtime_error("provider returned invalid JSON");
    }
    if (!parsed.contains("choices") || !parsed["choices"].is_array() ||
        parsed["choices"].empty() ||
        !parsed["choices"][0].contains("message") ||
        !parsed["choices"][0]["message"].is_object()) {
        throw std::runtime_error("provider response is missing assistant message");
    }
    const Json& message = parsed["choices"][0]["message"];
    ProviderCompletion completion;
    if (message.contains("content") && !message["content"].is_null()) {
        if (!message["content"].is_string()) {
            throw std::runtime_error("provider assistant content is invalid");
        }
        completion.content = message["content"].get<std::string>();
    }
    if (message.contains("tool_calls") && !message["tool_calls"].is_null()) {
        if (!message["tool_calls"].is_array() ||
            message["tool_calls"].size() > 8U) {
            throw std::runtime_error("provider tool call list is invalid");
        }
        for (const Json& call : message["tool_calls"]) {
            if (!call.is_object() || !call.contains("id") ||
                !call["id"].is_string() || !call.contains("type") ||
                call["type"] != "function" || !call.contains("function") ||
                !call["function"].is_object() ||
                !call["function"].contains("name") ||
                !call["function"]["name"].is_string() ||
                !call["function"].contains("arguments") ||
                !call["function"]["arguments"].is_string()) {
                throw std::runtime_error("provider returned an invalid tool call");
            }
            const std::string id = call["id"].get<std::string>();
            const std::string name = call["function"]["name"].get<std::string>();
            const std::string encoded_arguments =
                call["function"]["arguments"].get<std::string>();
            if (id.empty() || id.size() > 128U || name.empty() ||
                name.size() > 64U || encoded_arguments.size() > 16384U) {
                throw std::runtime_error("provider tool call exceeds limits");
            }
            Json arguments;
            try {
                arguments = Json::parse(encoded_arguments);
            } catch (const Json::exception&) {
                throw std::runtime_error(
                    "provider tool call arguments are invalid JSON");
            }
            if (!arguments.is_object()) {
                throw std::runtime_error(
                    "provider tool call arguments must be an object");
            }
            completion.tool_calls.push_back(
                ProviderToolCall{id, name, std::move(arguments)});
        }
    }
    if (completion.tool_calls.empty() && completion.content.empty()) {
        throw std::runtime_error("provider returned neither content nor tool calls");
    }
    return completion;
}

} // namespace hermes
