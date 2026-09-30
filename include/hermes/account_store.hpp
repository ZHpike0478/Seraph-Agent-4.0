#pragma once

#include <filesystem>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace hermes {

struct UserAccount {
    std::int64_t id;
    std::string email;
    std::string display_name;
    std::string role;
    bool disabled{false};
};

struct IssuedToken {
    std::string access_token;
    UserAccount user;
    std::int64_t expires_at;
};

class AccountStore {
public:
    explicit AccountStore(const std::filesystem::path& path);
    ~AccountStore();

    AccountStore(const AccountStore&) = delete;
    AccountStore& operator=(const AccountStore&) = delete;

    UserAccount create_account(std::string_view email, std::string_view password,
                               std::string_view role,
                               std::string_view display_name = {});
    UserAccount create_account_as(const UserAccount& actor, std::string_view email,
                                  std::string_view password,
                                  std::string_view display_name = {},
                                  std::string_view role = "user");
    [[nodiscard]] UserAccount bootstrap_admin(std::string_view email,
                                              std::string_view password);
    [[nodiscard]] IssuedToken login(std::string_view email,
                                    std::string_view password);
    [[nodiscard]] UserAccount authenticate(std::string_view access_token);
    [[nodiscard]] IssuedToken issue_token(const UserAccount& account);
    [[nodiscard]] UserAccount find_verified_oidc_email(std::string_view email) const;
    [[nodiscard]] std::vector<UserAccount> list_accounts() const;
    void set_account_disabled(std::int64_t account_id, bool disabled);
    void delete_account(std::int64_t account_id);
    void revoke(std::string_view access_token);
    [[nodiscard]] std::int64_t account_count() const;

private:
    void initialize_schema();
    [[nodiscard]] std::string hash_password(std::string_view password,
                                            std::string_view salt) const;
    [[nodiscard]] bool verify_password(std::string_view password,
                                      std::string_view salt,
                                      std::string_view expected_hash) const;
    [[nodiscard]] std::string hash_token(std::string_view token) const;
    [[nodiscard]] UserAccount find_by_email(std::string_view email) const;
    void validate_account_input(std::string_view email, std::string_view password,
                                std::string_view role) const;
    sqlite3* database_{nullptr};
};

} // namespace hermes
