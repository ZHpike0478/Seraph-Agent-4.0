#pragma once

#include <string>

namespace hermes {

struct ChatMessage {
    std::string role;
    std::string content;
};

} // namespace hermes
