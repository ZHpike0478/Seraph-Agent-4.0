#pragma once

#include "hermes/chat_message.hpp"
#include "hermes/http_client.hpp"
#include "hermes/http_request_client.hpp"
#include "hermes/tool_registry.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace hermes {

struct ProviderMessage {
    std::string role;
    std::string content;
    std::string tool_call_id;
    nlohmann::json tool_calls;
};

struct ProviderToolCall {
    std::string id;
    std::string name;
    nlohmann::json arguments;
};

struct ProviderCompletion {
    std::string content;
    std::vector<ProviderToolCall> tool_calls;
};

class OpenAICompatibleProvider {
public:
    OpenAICompatibleProvider(std::shared_ptr<IHttpClient> http_client,
                             std::string base_url, std::string model,
                             std::string api_key);

    [[nodiscard]] std::string stream(
        const std::vector<ChatMessage>& messages,
        const std::function<void(std::string_view)>& on_token) const;
    [[nodiscard]] ProviderCompletion complete_with_tools(
        IHttpRequestClient& request_client,
        const std::vector<ProviderMessage>& messages,
        const std::vector<ToolDefinition>& tools) const;

private:
    std::shared_ptr<IHttpClient> http_client_;
    std::string base_url_;
    std::string model_;
    std::string api_key_;
};

} // namespace hermes
