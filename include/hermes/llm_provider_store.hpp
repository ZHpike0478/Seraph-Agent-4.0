#pragma once

#include <array>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

struct sqlite3;

namespace hermes {

struct LlmProviderConfiguration {
    std::string name;
    std::string base_url;
    std::string model;
    std::string api_key;
    bool credential_configured{false};
};

class LlmProviderStore {
public:
    LlmProviderStore(const std::filesystem::path& database_path,
                     std::string encryption_key_hex);
    ~LlmProviderStore();

    LlmProviderStore(const LlmProviderStore&) = delete;
    LlmProviderStore& operator=(const LlmProviderStore&) = delete;

    [[nodiscard]] bool credential_encryption_ready() const;
    [[nodiscard]] std::optional<LlmProviderConfiguration> status() const;
    [[nodiscard]] std::optional<LlmProviderConfiguration> active() const;
    void configure(std::string_view name, std::string_view base_url,
                   std::string_view model,
                   const std::optional<std::string>& new_api_key,
                   bool clear_api_key);
    void clear();

private:
    [[nodiscard]] std::string encrypt(std::string_view plaintext,
                                      std::array<unsigned char, 12>& nonce,
                                      std::array<unsigned char, 16>& tag) const;
    [[nodiscard]] std::string decrypt(std::string_view ciphertext,
                                      const unsigned char* nonce,
                                      const unsigned char* tag) const;

    sqlite3* database_{nullptr};
    std::array<unsigned char, 32> encryption_key_{};
    bool encryption_ready_{false};
    mutable std::mutex mutex_;
};

} // namespace hermes
