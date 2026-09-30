#pragma once

#include "hermes/http_request_client.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace hermes {

class IEmbedder {
public:
    virtual ~IEmbedder() = default;
    virtual std::vector<float> embed(std::string_view text) = 0;
};

class IHttpRequestClient;
struct RagDocumentPage;

class OpenAICompatibleEmbedder final : public IEmbedder {
public:
    OpenAICompatibleEmbedder(std::shared_ptr<IHttpRequestClient> http_client,
                             std::string base_url, std::string model,
                             std::string api_key, std::size_t expected_dimensions);
    std::vector<float> embed(std::string_view text) override;
    void set_api_key(std::string api_key);

private:
    std::shared_ptr<IHttpRequestClient> http_client_;
    std::string endpoint_;
    std::string model_;
    std::string api_key_;
    std::size_t expected_dimensions_;
    std::mutex api_key_mutex_;
};

class IVectorBackend {
public:
    virtual ~IVectorBackend() = default;
    virtual void ensure_collection(std::string_view collection,
                                  std::size_t vector_size) = 0;
    virtual void upsert(std::string_view collection, std::string_view point_id,
                        const std::vector<float>& vector,
                        const nlohmann::json& payload) = 0;
    [[nodiscard]] virtual std::vector<struct RagChunk> search(
        std::string_view collection, const std::vector<float>& vector,
        std::size_t limit) = 0;
    [[nodiscard]] virtual RagDocumentPage list_documents(
        std::string_view collection, std::string_view cursor,
        std::size_t point_limit) const = 0;
    [[nodiscard]] virtual bool delete_document(
        std::string_view collection, std::string_view document_id) const = 0;
    virtual void delete_collection(std::string_view collection) const = 0;
};

struct RagChunk {
    std::string text;
    float score;
    std::string document_id;
};

struct RagDocument {
    std::string document_id;
    std::string title;
};

struct RagDocumentPage {
    std::vector<RagDocument> documents;
    std::string next_cursor;
};

class QdrantVectorBackend final : public IVectorBackend {
public:
    QdrantVectorBackend(std::shared_ptr<IHttpRequestClient> http_client,
                        std::string base_url, std::string api_key);
    void ensure_collection(std::string_view collection,
                           std::size_t vector_size) override;
    void upsert(std::string_view collection, std::string_view point_id,
                const std::vector<float>& vector,
                const nlohmann::json& payload) override;
    [[nodiscard]] std::vector<RagChunk> search(
        std::string_view collection, const std::vector<float>& vector,
        std::size_t limit) override;
    [[nodiscard]] RagDocumentPage list_documents(
        std::string_view collection, std::string_view cursor,
        std::size_t point_limit) const override;
    [[nodiscard]] bool delete_document(std::string_view collection,
                                       std::string_view document_id) const override;
    void delete_collection(std::string_view collection) const override;

private:
    [[nodiscard]] nlohmann::json request_json(
        std::string_view method, std::string_view path,
        const nlohmann::json& body = nlohmann::json::object()) const;
    std::shared_ptr<IHttpRequestClient> http_client_;
    std::string base_url_;
    std::string api_key_;
};

class QdrantRagStore {
public:
    QdrantRagStore(std::shared_ptr<IVectorBackend> backend,
                   std::shared_ptr<IEmbedder> embedder,
                   std::string shared_collection,
                   std::size_t vector_dimensions,
                   std::size_t chunk_bytes = 1200,
                   std::size_t overlap_bytes = 200);
    void initialize();
    [[nodiscard]] std::string add_shared_document(std::string_view owner_id,
                                                  std::string_view title,
                                                  std::string_view text);
    [[nodiscard]] std::string add_user_document(std::string_view user_id,
                                                std::string_view title,
                                                std::string_view text);
    [[nodiscard]] std::vector<RagChunk> search(std::string_view user_id,
                                               std::string_view query,
                                               std::size_t limit);
    [[nodiscard]] RagDocumentPage list_shared_documents(
        std::string_view cursor, std::size_t point_limit) const;
    [[nodiscard]] RagDocumentPage list_user_documents(
        std::string_view user_id, std::string_view cursor,
        std::size_t point_limit) const;
    [[nodiscard]] bool delete_shared_document(std::string_view document_id) const;
    [[nodiscard]] bool delete_user_document(std::string_view user_id,
                                            std::string_view document_id) const;
    void delete_user_collection(std::string_view user_id) const;
    [[nodiscard]] const std::string& shared_collection() const;

private:
    [[nodiscard]] std::string add_document(std::string_view collection,
                                           std::string_view owner_id,
                                           std::string_view title,
                                           std::string_view text);
    [[nodiscard]] std::string user_collection(std::string_view user_id) const;
    [[nodiscard]] std::vector<std::string> split_chunks(std::string_view text) const;
    std::shared_ptr<IVectorBackend> backend_;
    std::shared_ptr<IEmbedder> embedder_;
    std::string shared_collection_;
    std::size_t vector_dimensions_;
    std::size_t chunk_bytes_;
    std::size_t overlap_bytes_;
};

} // namespace hermes
