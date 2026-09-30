#include "hermes/llm_provider_store.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <string_view>

namespace hermes {
namespace {

constexpr std::size_t kEncryptionKeyHexLength = 64U;
constexpr std::size_t kNonceLength = 12U;
constexpr std::size_t kTagLength = 16U;

void check_sqlite(sqlite3* database, int result, std::string_view operation) {
    if (result != SQLITE_OK && result != SQLITE_DONE && result != SQLITE_ROW) {
        throw std::runtime_error(std::string(operation) + ": " +
                                 sqlite3_errmsg(database));
    }
}

unsigned char hex_nibble(char value) {
    if (value >= '0' && value <= '9') {
        return static_cast<unsigned char>(value - '0');
    }
    if (value >= 'a' && value <= 'f') {
        return static_cast<unsigned char>(value - 'a' + 10);
    }
    if (value >= 'A' && value <= 'F') {
        return static_cast<unsigned char>(value - 'A' + 10);
    }
    throw std::invalid_argument(
        "HERMES_PROVIDER_ENCRYPTION_KEY must be 64 hexadecimal characters");
}

void bind_text(sqlite3_stmt* statement, int index, std::string_view value) {
    check_sqlite(sqlite3_db_handle(statement),
                 sqlite3_bind_text(statement, index, value.data(),
                                   static_cast<int>(value.size()), SQLITE_TRANSIENT),
                 "bind provider configuration");
}

void bind_blob(sqlite3_stmt* statement, int index,
               const unsigned char* value, std::size_t size) {
    check_sqlite(sqlite3_db_handle(statement),
                 sqlite3_bind_blob(statement, index, value,
                                   static_cast<int>(size), SQLITE_TRANSIENT),
                 "bind encrypted provider credential");
}

std::string column_text(sqlite3_stmt* statement, int column) {
    const auto* text = sqlite3_column_text(statement, column);
    const int size = sqlite3_column_bytes(statement, column);
    return text == nullptr ? std::string{}
                           : std::string(reinterpret_cast<const char*>(text),
                                         static_cast<std::size_t>(size));
}

} // namespace

LlmProviderStore::LlmProviderStore(
    const std::filesystem::path& database_path, std::string encryption_key_hex) {
    if (!encryption_key_hex.empty()) {
        if (encryption_key_hex.size() != kEncryptionKeyHexLength) {
            throw std::invalid_argument(
                "HERMES_PROVIDER_ENCRYPTION_KEY must be 64 hexadecimal characters");
        }
        for (std::size_t index = 0; index < encryption_key_.size(); ++index) {
            encryption_key_[index] = static_cast<unsigned char>(
                (hex_nibble(encryption_key_hex[index * 2U]) << 4U) |
                hex_nibble(encryption_key_hex[index * 2U + 1U]));
        }
        encryption_ready_ = true;
        OPENSSL_cleanse(encryption_key_hex.data(), encryption_key_hex.size());
    }

    const int open_result =
        sqlite3_open_v2(database_path.string().c_str(), &database_,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                            SQLITE_OPEN_FULLMUTEX,
                        nullptr);
    if (open_result != SQLITE_OK) {
        const std::string message =
            database_ == nullptr ? "unable to open provider database"
                                 : sqlite3_errmsg(database_);
        if (database_ != nullptr) {
            sqlite3_close(database_);
            database_ = nullptr;
        }
        throw std::runtime_error("open provider configuration database: " + message);
    }
    sqlite3_busy_timeout(database_, 5000);
    char* error = nullptr;
    const int result = sqlite3_exec(
        database_,
        "CREATE TABLE IF NOT EXISTS llm_provider_configuration ("
        "id INTEGER PRIMARY KEY CHECK(id=1),"
        "name TEXT NOT NULL,"
        "base_url TEXT NOT NULL,"
        "model TEXT NOT NULL,"
        "encrypted_api_key BLOB,"
        "nonce BLOB,"
        "authentication_tag BLOB"
        ");",
        nullptr, nullptr, &error);
    if (result != SQLITE_OK) {
        const std::string message =
            error == nullptr ? sqlite3_errmsg(database_) : error;
        sqlite3_free(error);
        sqlite3_close(database_);
        database_ = nullptr;
        throw std::runtime_error("initialize provider configuration: " + message);
    }
}

LlmProviderStore::~LlmProviderStore() {
    OPENSSL_cleanse(encryption_key_.data(), encryption_key_.size());
    if (database_ != nullptr) {
        sqlite3_close(database_);
    }
}

bool LlmProviderStore::credential_encryption_ready() const {
    return encryption_ready_;
}

std::optional<LlmProviderConfiguration> LlmProviderStore::status() const {
    std::lock_guard lock(mutex_);
    sqlite3_stmt* statement = nullptr;
    check_sqlite(database_,
                 sqlite3_prepare_v2(
                     database_,
                     "SELECT name,base_url,model,encrypted_api_key "
                     "FROM llm_provider_configuration WHERE id=1",
                     -1, &statement, nullptr),
                 "prepare provider status");
    const int result = sqlite3_step(statement);
    if (result == SQLITE_DONE) {
        sqlite3_finalize(statement);
        return std::nullopt;
    }
    check_sqlite(database_, result, "read provider status");
    LlmProviderConfiguration configuration;
    configuration.name = column_text(statement, 0);
    configuration.base_url = column_text(statement, 1);
    configuration.model = column_text(statement, 2);
    configuration.credential_configured =
        sqlite3_column_type(statement, 3) != SQLITE_NULL;
    sqlite3_finalize(statement);
    return configuration;
}

std::optional<LlmProviderConfiguration> LlmProviderStore::active() const {
    std::lock_guard lock(mutex_);
    sqlite3_stmt* statement = nullptr;
    check_sqlite(database_,
                 sqlite3_prepare_v2(
                     database_,
                     "SELECT name,base_url,model,encrypted_api_key,nonce,"
                     "authentication_tag FROM llm_provider_configuration WHERE id=1",
                     -1, &statement, nullptr),
                 "prepare active provider");
    const int result = sqlite3_step(statement);
    if (result == SQLITE_DONE) {
        sqlite3_finalize(statement);
        return std::nullopt;
    }
    check_sqlite(database_, result, "read active provider");
    LlmProviderConfiguration configuration;
    configuration.name = column_text(statement, 0);
    configuration.base_url = column_text(statement, 1);
    configuration.model = column_text(statement, 2);
    configuration.credential_configured =
        sqlite3_column_type(statement, 3) != SQLITE_NULL;
    if (configuration.credential_configured) {
        if (!encryption_ready_ || sqlite3_column_bytes(statement, 4) !=
                                      static_cast<int>(kNonceLength) ||
            sqlite3_column_bytes(statement, 5) != static_cast<int>(kTagLength)) {
            sqlite3_finalize(statement);
            throw std::runtime_error(
                "provider credential cannot be decrypted; verify "
                "HERMES_PROVIDER_ENCRYPTION_KEY");
        }
        const auto* nonce = static_cast<const unsigned char*>(
            sqlite3_column_blob(statement, 4));
        const auto* tag = static_cast<const unsigned char*>(
            sqlite3_column_blob(statement, 5));
        const auto* ciphertext = static_cast<const char*>(
            sqlite3_column_blob(statement, 3));
        const int ciphertext_size = sqlite3_column_bytes(statement, 3);
        try {
            configuration.api_key = decrypt(
                std::string_view(
                    ciphertext, static_cast<std::size_t>(ciphertext_size)),
                nonce, tag);
        } catch (...) {
            sqlite3_finalize(statement);
            throw;
        }
    }
    sqlite3_finalize(statement);
    return configuration;
}

void LlmProviderStore::configure(
    std::string_view name, std::string_view base_url, std::string_view model,
    const std::optional<std::string>& new_api_key, bool clear_api_key) {
    if (name.empty() || name.size() > 128U || base_url.empty() ||
        base_url.size() > 2048U || model.empty() || model.size() > 256U ||
        (new_api_key && new_api_key->size() > 4096U) ||
        (clear_api_key && new_api_key && !new_api_key->empty())) {
        throw std::invalid_argument("LLM provider configuration is invalid");
    }

    std::optional<std::string> encrypted;
    std::array<unsigned char, kNonceLength> nonce{};
    std::array<unsigned char, kTagLength> tag{};
    if (new_api_key && !new_api_key->empty()) {
        if (!encryption_ready_) {
            throw std::logic_error(
                "HERMES_PROVIDER_ENCRYPTION_KEY is required to save API credentials");
        }
        encrypted = encrypt(*new_api_key, nonce, tag);
    }

    std::lock_guard lock(mutex_);
    check_sqlite(database_, sqlite3_exec(database_, "BEGIN IMMEDIATE", nullptr,
                                         nullptr, nullptr),
                 "begin provider configuration update");
    try {
        if (!encrypted && !clear_api_key) {
            sqlite3_stmt* old = nullptr;
            check_sqlite(database_,
                         sqlite3_prepare_v2(
                             database_,
                             "SELECT encrypted_api_key,nonce,authentication_tag "
                             "FROM llm_provider_configuration WHERE id=1",
                             -1, &old, nullptr),
                         "prepare saved provider credential");
            const int old_result = sqlite3_step(old);
            if (old_result == SQLITE_ROW &&
                sqlite3_column_type(old, 0) != SQLITE_NULL) {
                const auto copy_column = [old](int column) {
                    const auto* bytes = static_cast<const unsigned char*>(
                        sqlite3_column_blob(old, column));
                    const int length = sqlite3_column_bytes(old, column);
                    return std::string(
                        reinterpret_cast<const char*>(bytes),
                        static_cast<std::size_t>(length));
                };
                encrypted = copy_column(0);
                const std::string old_nonce = copy_column(1);
                const std::string old_tag = copy_column(2);
                std::copy(old_nonce.begin(), old_nonce.end(), nonce.begin());
                std::copy(old_tag.begin(), old_tag.end(), tag.begin());
            } else if (old_result != SQLITE_ROW && old_result != SQLITE_DONE) {
                sqlite3_finalize(old);
                check_sqlite(database_, old_result, "read saved provider credential");
            }
            sqlite3_finalize(old);
        }

        sqlite3_stmt* statement = nullptr;
        check_sqlite(database_,
                     sqlite3_prepare_v2(
                         database_,
                         "INSERT INTO llm_provider_configuration "
                         "(id,name,base_url,model,encrypted_api_key,nonce,"
                         "authentication_tag) VALUES (1,?1,?2,?3,?4,?5,?6) "
                         "ON CONFLICT(id) DO UPDATE SET name=excluded.name,"
                         "base_url=excluded.base_url,model=excluded.model,"
                         "encrypted_api_key=excluded.encrypted_api_key,"
                         "nonce=excluded.nonce,"
                         "authentication_tag=excluded.authentication_tag",
                         -1, &statement, nullptr),
                     "prepare provider configuration update");
        bind_text(statement, 1, name);
        bind_text(statement, 2, base_url);
        bind_text(statement, 3, model);
        if (encrypted) {
            bind_blob(statement, 4,
                      reinterpret_cast<const unsigned char*>(encrypted->data()),
                      encrypted->size());
            bind_blob(statement, 5, nonce.data(), nonce.size());
            bind_blob(statement, 6, tag.data(), tag.size());
        } else {
            check_sqlite(database_, sqlite3_bind_null(statement, 4),
                         "clear encrypted provider credential");
            check_sqlite(database_, sqlite3_bind_null(statement, 5),
                         "clear provider credential nonce");
            check_sqlite(database_, sqlite3_bind_null(statement, 6),
                         "clear provider credential tag");
        }
        const int result = sqlite3_step(statement);
        sqlite3_finalize(statement);
        check_sqlite(database_, result, "write provider configuration");
        check_sqlite(database_,
                     sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr),
                     "commit provider configuration");
    } catch (...) {
        sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        throw;
    }
}

void LlmProviderStore::clear() {
    std::lock_guard lock(mutex_);
    check_sqlite(database_,
                 sqlite3_exec(database_,
                              "DELETE FROM llm_provider_configuration WHERE id=1",
                              nullptr, nullptr, nullptr),
                 "clear provider configuration");
}

std::string LlmProviderStore::encrypt(
    std::string_view plaintext, std::array<unsigned char, kNonceLength>& nonce,
    std::array<unsigned char, kTagLength>& tag) const {
    if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
        throw std::runtime_error("generate provider credential nonce");
    }
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    if (context == nullptr) {
        throw std::runtime_error("allocate provider credential encryptor");
    }
    std::string ciphertext(plaintext.size() + EVP_MAX_BLOCK_LENGTH, '\0');
    int output_size = 0;
    int final_size = 0;
    const bool success =
        EVP_EncryptInit_ex(context, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_SET_IVLEN,
                            static_cast<int>(nonce.size()), nullptr) == 1 &&
        EVP_EncryptInit_ex(context, nullptr, nullptr, encryption_key_.data(),
                           nonce.data()) == 1 &&
        EVP_EncryptUpdate(context,
                          reinterpret_cast<unsigned char*>(ciphertext.data()),
                          &output_size,
                          reinterpret_cast<const unsigned char*>(plaintext.data()),
                          static_cast<int>(plaintext.size())) == 1 &&
        EVP_EncryptFinal_ex(
            context,
            reinterpret_cast<unsigned char*>(ciphertext.data()) + output_size,
            &final_size) == 1 &&
        EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_GET_TAG,
                            static_cast<int>(tag.size()), tag.data()) == 1;
    EVP_CIPHER_CTX_free(context);
    if (!success) {
        OPENSSL_cleanse(ciphertext.data(), ciphertext.size());
        throw std::runtime_error("encrypt provider credential");
    }
    ciphertext.resize(static_cast<std::size_t>(output_size + final_size));
    return ciphertext;
}

std::string LlmProviderStore::decrypt(
    std::string_view ciphertext, const unsigned char* nonce,
    const unsigned char* tag) const {
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    if (context == nullptr) {
        throw std::runtime_error("allocate provider credential decryptor");
    }
    std::string plaintext(ciphertext.size() + EVP_MAX_BLOCK_LENGTH, '\0');
    int output_size = 0;
    int final_size = 0;
    std::array<unsigned char, kTagLength> tag_copy{};
    std::copy_n(tag, tag_copy.size(), tag_copy.begin());
    bool success =
        EVP_DecryptInit_ex(context, EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
        EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_SET_IVLEN,
                            static_cast<int>(kNonceLength), nullptr) == 1 &&
        EVP_DecryptInit_ex(context, nullptr, nullptr, encryption_key_.data(),
                           nonce) == 1 &&
        EVP_DecryptUpdate(context,
                          reinterpret_cast<unsigned char*>(plaintext.data()),
                          &output_size,
                          reinterpret_cast<const unsigned char*>(ciphertext.data()),
                          static_cast<int>(ciphertext.size())) == 1 &&
        EVP_CIPHER_CTX_ctrl(context, EVP_CTRL_GCM_SET_TAG,
                            static_cast<int>(kTagLength),
                            tag_copy.data()) == 1;
    if (success) {
        success = EVP_DecryptFinal_ex(
                      context,
                      reinterpret_cast<unsigned char*>(plaintext.data()) +
                          output_size,
                      &final_size) == 1;
    }
    EVP_CIPHER_CTX_free(context);
    OPENSSL_cleanse(tag_copy.data(), tag_copy.size());
    if (!success) {
        OPENSSL_cleanse(plaintext.data(), plaintext.size());
        throw std::runtime_error(
            "provider credential authentication failed; verify "
            "HERMES_PROVIDER_ENCRYPTION_KEY");
    }
    plaintext.resize(static_cast<std::size_t>(output_size + final_size));
    return plaintext;
}

} // namespace hermes
