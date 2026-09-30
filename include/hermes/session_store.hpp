#pragma once

#include "hermes/chat_message.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace hermes {

struct SessionSummary {
    std::string session_id;
    std::string model;
    int message_count;
};

class SessionStore {
public:
    explicit SessionStore(const std::filesystem::path& path);
    ~SessionStore();

    SessionStore(const SessionStore&) = delete;
    SessionStore& operator=(const SessionStore&) = delete;

    void append_message(std::string_view session_id, std::string_view role,
                        std::string_view content);
    void append_turn(std::string_view session_id, std::string_view user_content,
                     std::string_view assistant_content);
    void ensure_session(std::string_view session_id, std::string_view default_model);
    [[nodiscard]] bool session_exists(std::string_view session_id) const;
    [[nodiscard]] std::string model_for(std::string_view session_id) const;
    void set_model(std::string_view session_id, std::string_view model);
    [[nodiscard]] std::vector<SessionSummary> list_sessions() const;
    [[nodiscard]] std::vector<ChatMessage> load(std::string_view session_id) const;
    void delete_sessions_with_prefix(std::string_view prefix);

private:
    void insert_message(std::string_view session_id, std::string_view role,
                        std::string_view content) const;

    sqlite3* database_{nullptr};
};

} // namespace hermes
