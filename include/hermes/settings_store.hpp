#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace hermes {

struct SettingRecord {
    std::int64_t id;
    nlohmann::json data;
};

class SettingsStore {
public:
    explicit SettingsStore(const std::filesystem::path& path);
    ~SettingsStore();

    SettingsStore(const SettingsStore&) = delete;
    SettingsStore& operator=(const SettingsStore&) = delete;

    [[nodiscard]] std::vector<SettingRecord> list(
        std::int64_t account_id, std::string_view category) const;
    [[nodiscard]] SettingRecord create(std::int64_t account_id,
                                       std::string_view category,
                                       const nlohmann::json& data);
    [[nodiscard]] bool update(std::int64_t account_id, std::string_view category,
                              std::int64_t setting_id,
                              const nlohmann::json& data);
    [[nodiscard]] bool erase(std::int64_t account_id,
                             std::string_view category,
                             std::int64_t setting_id);
    [[nodiscard]] std::string theme(std::int64_t account_id) const;
    void set_theme(std::int64_t account_id, std::string_view theme);

private:
    static void validate_account_id(std::int64_t account_id);
    static void validate_category(std::string_view category);
    static void validate_record(const nlohmann::json& data);

    sqlite3* database_{nullptr};
};

} // namespace hermes
