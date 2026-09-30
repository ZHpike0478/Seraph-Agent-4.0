#include "hermes/qdrant_rag_store.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <stdexcept>
#include <string>
#include <utility>

namespace hermes {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kDocumentScrollBatchSize = 128U;
constexpr std::size_t kMaximumDocumentScrollPages = 40U;

bool valid_identifier(std::string_view value, std::size_t maximum_size) {
    return !value.empty() && value.size() <= maximum_size &&
           std::all_of(value.begin(), value.end(), [](unsigned char ch) {
               return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                      (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
           });
}

std::string append_path(std::string base, std::string_view path) {
    while (!base.empty() && base.back() == '/') {
        base.pop_back();
    }
    base.append(path);
    return base;
}

std::string random_id() {
    unsigned char bytes[16]{};
    if (RAND_bytes(bytes, static_cast<int>(sizeof(bytes))) != 1) {
        throw std::runtime_error("generate document identifier");
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string id;
    id.reserve(36U);
    for (std::size_t index = 0; index < sizeof(bytes); ++index) {
        if (index == 4U || index == 6U || index == 8U || index == 10U) {
            id.push_back('-');
        }
        id.push_back(digits[bytes[index] >> 4U]);
        id.push_back(digits[bytes[index] & 0x0fU]);
    }
    return id;
}

void require_https_when_secret(std::string_view url, std::string_view secret) {
    if (!secret.empty() && !url.starts_with("https://")) {
        throw std::invalid_argument("refusing to send credentials over unencrypted HTTP");
    }
    if (!url.starts_with("https://") && !url.starts_with("http://")) {
        throw std::invalid_argument("service URL must use HTTP or HTTPS");
    }
}

std::string qdrant_collection_path(std::string_view collection) {
    if (!valid_identifier(collection, 128U)) {
        throw std::invalid_argument("invalid Qdrant collection name");
    }
    return "/collections/" + std::string(collection);
}

Json document_filter(std::string_view document_id) {
    if (!valid_identifier(document_id, 64U)) {
        throw std::invalid_argument("invalid document identifier");
    }
    return Json{{"must",
                 Json::array({Json{{"key", "document_id"},
                                   {"match", {{"value", document_id}}}}})}};
}

std::string qdrant_cursor(const Json& point) {
    if (!point.contains("id")) {
        throw std::runtime_error("Qdrant document point is missing its identifier");
    }
    const Json& id = point["id"];
    if (!id.is_string() && !id.is_number_integer()) {
        throw std::runtime_error("Qdrant returned an invalid document cursor");
    }
    return id.is_string() ? id.get<std::string>() : id.dump();
}

Json parse_success_body(const HttpResult& response, std::string_view operation) {
    if (response.status_code < 200 || response.status_code >= 300) {
        throw std::runtime_error(std::string(operation) + " returned HTTP " +
                                 std::to_string(response.status_code));
    }
    if (response.body.empty()) {
        return Json::object();
    }
    try {
        return Json::parse(response.body);
    } catch (const Json::exception&) {
        throw std::runtime_error(std::string(operation) +
                                 " returned invalid JSON");
    }
}

} // namespace

OpenAICompatibleEmbedder::OpenAICompatibleEmbedder(
    std::shared_ptr<IHttpRequestClient> http_client, std::string base_url,
    std::string model, std::string api_key, std::size_t expected_dimensions)
    : http_client_(std::move(http_client)),
      endpoint_(append_path(std::move(base_url), "/embeddings")),
      model_(std::move(model)),
      api_key_(std::move(api_key)),
      expected_dimensions_(expected_dimensions) {
    if (!http_client_) {
        throw std::invalid_argument("embedding HTTP client must not be null");
    }
    require_https_when_secret(endpoint_, api_key_);
    if (model_.empty() || expected_dimensions_ == 0U ||
        expected_dimensions_ > 65536U) {
        throw std::invalid_argument("embedding model and vector dimensions are required");
    }
}

std::vector<float> OpenAICompatibleEmbedder::embed(std::string_view text) {
    if (text.empty() || text.size() > 1024U * 1024U) {
        throw std::invalid_argument("embedding input must be between 1 byte and 1 MiB");
    }
    Json payload{{"model", model_}, {"input", text}};
    std::vector<std::string> headers{"Content-Type: application/json"};
    std::string api_key;
    {
        std::lock_guard lock(api_key_mutex_);
        api_key = api_key_;
    }
    if (!api_key.empty()) {
        headers.push_back("Authorization: Bearer " + api_key);
    }
    const HttpResult response =
        http_client_->request("POST", endpoint_, headers, payload.dump());
    const Json parsed = parse_success_body(response, "embedding request");
    if (!parsed.contains("data") || !parsed["data"].is_array() ||
        parsed["data"].empty() || !parsed["data"][0].contains("embedding") ||
        !parsed["data"][0]["embedding"].is_array()) {
        throw std::runtime_error("embedding response is missing a vector");
    }
    const Json& encoded = parsed["data"][0]["embedding"];
    if (encoded.size() != expected_dimensions_) {
        throw std::runtime_error("embedding vector has an unexpected dimension");
    }
    std::vector<float> vector;
    vector.reserve(encoded.size());
    for (const Json& component : encoded) {
        if (!component.is_number()) {
            throw std::runtime_error("embedding vector contains a non-numeric value");
        }
        const double value = component.get<double>();
        if (!std::isfinite(value) || std::abs(value) > 1.0e6) {
            throw std::runtime_error("embedding vector contains an invalid value");
        }
        vector.push_back(static_cast<float>(value));
    }
    return vector;
}

void OpenAICompatibleEmbedder::set_api_key(std::string api_key) {
    if (!api_key.empty() && !endpoint_.starts_with("https://")) {
        throw std::invalid_argument(
            "refusing to send embedding credentials over unencrypted HTTP");
    }
    std::lock_guard lock(api_key_mutex_);
    api_key_ = std::move(api_key);
}

QdrantVectorBackend::QdrantVectorBackend(
    std::shared_ptr<IHttpRequestClient> http_client, std::string base_url,
    std::string api_key)
    : http_client_(std::move(http_client)),
      base_url_(std::move(base_url)),
      api_key_(std::move(api_key)) {
    if (!http_client_) {
        throw std::invalid_argument("Qdrant HTTP client must not be null");
    }
    require_https_when_secret(base_url_, api_key_);
    while (!base_url_.empty() && base_url_.back() == '/') {
        base_url_.pop_back();
    }
}

Json QdrantVectorBackend::request_json(std::string_view method,
                                      std::string_view path,
                                      const Json& body) const {
    std::vector<std::string> headers{"Content-Type: application/json"};
    if (!api_key_.empty()) {
        headers.push_back("api-key: " + api_key_);
    }
    const HttpResult response = http_client_->request(
        method, base_url_ + std::string(path), headers,
        method == "GET" ? "" : body.dump());
    return parse_success_body(response, "Qdrant operation");
}

void QdrantVectorBackend::ensure_collection(std::string_view collection,
                                            std::size_t vector_size) {
    if (vector_size == 0U || vector_size > 65536U) {
        throw std::invalid_argument("Qdrant vector size is invalid");
    }
    const std::string path = qdrant_collection_path(collection);
    std::vector<std::string> headers;
    if (!api_key_.empty()) {
        headers.push_back("api-key: " + api_key_);
    }
    const HttpResult existing =
        http_client_->request("GET", base_url_ + path, headers);
    if (existing.status_code >= 200 && existing.status_code < 300) {
        return;
    }
    if (existing.status_code != 404) {
        throw std::runtime_error("Qdrant collection check returned HTTP " +
                                 std::to_string(existing.status_code));
    }
    const Json body{{"vectors",
                     {{"size", vector_size}, {"distance", "Cosine"}}}};
    headers.push_back("Content-Type: application/json");
    const HttpResult created =
        http_client_->request("PUT", base_url_ + path, headers, body.dump());
    if (created.status_code < 200 || created.status_code >= 300) {
        if (created.status_code == 409) {
            return;
        }
        throw std::runtime_error("create Qdrant collection returned HTTP " +
                                 std::to_string(created.status_code));
    }
}

void QdrantVectorBackend::upsert(std::string_view collection,
                                 std::string_view point_id,
                                 const std::vector<float>& vector,
                                 const Json& payload) {
    if (!valid_identifier(point_id, 128U) || vector.empty()) {
        throw std::invalid_argument("Qdrant point identifier and vector are required");
    }
    const std::string path = qdrant_collection_path(collection) + "/points?wait=true";
    const Json body{{"points",
                     Json::array({Json{{"id", point_id},
                                       {"vector", vector},
                                       {"payload", payload}}})}};
    static_cast<void>(request_json("PUT", path, body));
}

std::vector<RagChunk> QdrantVectorBackend::search(
    std::string_view collection, const std::vector<float>& vector,
    std::size_t limit) {
    if (vector.empty() || limit == 0U || limit > 100U) {
        throw std::invalid_argument("Qdrant search vector or result limit is invalid");
    }
    const std::string path = qdrant_collection_path(collection) + "/points/query";
    const Json body{{"query", vector},
                    {"limit", limit},
                    {"with_payload", true},
                    {"score_threshold", 0.0}};
    const Json response = request_json("POST", path, body);
    if (!response.contains("result") || !response["result"].is_object() ||
        !response["result"].contains("points") ||
        !response["result"]["points"].is_array()) {
        throw std::runtime_error("Qdrant query response is missing points");
    }
    std::vector<RagChunk> chunks;
    for (const Json& point : response["result"]["points"]) {
        if (!point.contains("payload") || !point["payload"].is_object() ||
            !point.contains("score") || !point["score"].is_number()) {
            continue;
        }
        const Json& payload = point["payload"];
        if (!payload.contains("text") || !payload["text"].is_string()) {
            continue;
        }
        chunks.push_back(RagChunk{
            payload["text"].get<std::string>(),
            point["score"].get<float>(),
            payload.value("document_id", std::string{})});
    }
    return chunks;
}

RagDocumentPage QdrantVectorBackend::list_documents(
    std::string_view collection, std::string_view cursor,
    std::size_t point_limit) const {
    if (point_limit == 0U || point_limit > 100U) {
        throw std::invalid_argument("document page limit must be in the range 1..100");
    }
    std::string offset(cursor);
    if (offset.size() > 64U ||
        !std::all_of(offset.begin(), offset.end(), [](unsigned char ch) {
            return std::isalnum(ch) != 0 || ch == '-' || ch == '_';
        })) {
        if (!offset.empty()) {
            throw std::invalid_argument("document cursor is invalid");
        }
    }
    RagDocumentPage page;
    const std::string path =
        qdrant_collection_path(collection) + "/points/scroll";
    for (std::size_t page_index = 0;
         page_index < kMaximumDocumentScrollPages; ++page_index) {
        Json body{{"limit", kDocumentScrollBatchSize},
                  {"with_payload", true},
                  {"with_vector", false}};
        if (!offset.empty()) {
            body["offset"] = offset;
        }
        const Json response = request_json("POST", path, body);
        if (!response.contains("result") || !response["result"].is_object() ||
            !response["result"].contains("points") ||
            !response["result"]["points"].is_array()) {
            throw std::runtime_error(
                "Qdrant document listing response is missing points");
        }
        const Json& result = response["result"];
        const Json& points = result["points"];
        for (std::size_t index = 0; index < points.size(); ++index) {
            const Json& point = points[index];
            if (point.contains("payload") && point["payload"].is_object()) {
                const Json& payload = point["payload"];
                if (payload.contains("document_id") &&
                    payload["document_id"].is_string() &&
                    payload.contains("title") && payload["title"].is_string()) {
                    const std::string document_id =
                        payload["document_id"].get<std::string>();
                    const auto existing = std::find_if(
                        page.documents.begin(), page.documents.end(),
                        [&document_id](const RagDocument& document) {
                            return document.document_id == document_id;
                        });
                    if (existing == page.documents.end()) {
                        page.documents.push_back(RagDocument{
                            document_id, payload["title"].get<std::string>()});
                    }
                }
            }
            if (page.documents.size() == point_limit) {
                const bool has_more_points =
                    index + 1U < points.size() ||
                    (result.contains("next_page_offset") &&
                     !result["next_page_offset"].is_null());
                if (has_more_points) {
                    page.next_cursor = qdrant_cursor(point);
                }
                return page;
            }
        }
        if (!result.contains("next_page_offset") ||
            result["next_page_offset"].is_null()) {
            return page;
        }
        const Json& next_offset = result["next_page_offset"];
        if (!next_offset.is_string()) {
            throw std::runtime_error(
                "Qdrant returned an unsupported document cursor type");
        }
        offset = next_offset.get<std::string>();
        page.next_cursor = offset;
    }
    return page;
}

bool QdrantVectorBackend::delete_document(std::string_view collection,
                                          std::string_view document_id) const {
    const Json filter = document_filter(document_id);
    const Json check = request_json(
        "POST", qdrant_collection_path(collection) + "/points/scroll",
        Json{{"limit", 1}, {"with_payload", false}, {"filter", filter}});
    if (!check.contains("result") || !check["result"].is_object() ||
        !check["result"].contains("points") ||
        !check["result"]["points"].is_array()) {
        throw std::runtime_error("Qdrant document check response is invalid");
    }
    if (check["result"]["points"].empty()) {
        return false;
    }
    static_cast<void>(request_json(
        "POST", qdrant_collection_path(collection) + "/points/delete?wait=true",
        Json{{"filter", filter}}));
    return true;
}

void QdrantVectorBackend::delete_collection(std::string_view collection) const {
    const std::string path = qdrant_collection_path(collection);
    std::vector<std::string> headers;
    if (!api_key_.empty()) {
        headers.push_back("api-key: " + api_key_);
    }
    const HttpResult response =
        http_client_->request("DELETE", base_url_ + path, headers);
    if ((response.status_code >= 200 && response.status_code < 300) ||
        response.status_code == 404) {
        return;
    }
    throw std::runtime_error("delete Qdrant collection returned HTTP " +
                             std::to_string(response.status_code));
}

QdrantRagStore::QdrantRagStore(std::shared_ptr<IVectorBackend> backend,
                               std::shared_ptr<IEmbedder> embedder,
                               std::string shared_collection,
                               std::size_t vector_dimensions,
                               std::size_t chunk_bytes,
                               std::size_t overlap_bytes)
    : backend_(std::move(backend)),
      embedder_(std::move(embedder)),
      shared_collection_(std::move(shared_collection)),
      vector_dimensions_(vector_dimensions),
      chunk_bytes_(chunk_bytes),
      overlap_bytes_(overlap_bytes) {
    if (!backend_ || !embedder_) {
        throw std::invalid_argument("RAG backend and embedder are required");
    }
    if (!valid_identifier(shared_collection_, 128U) || vector_dimensions_ == 0U ||
        chunk_bytes_ == 0U || chunk_bytes_ > 16384U ||
        overlap_bytes_ >= chunk_bytes_) {
        throw std::invalid_argument("RAG collection or chunk settings are invalid");
    }
}

void QdrantRagStore::initialize() {
    backend_->ensure_collection(shared_collection_, vector_dimensions_);
}

std::string QdrantRagStore::add_shared_document(std::string_view owner_id,
                                                std::string_view title,
                                                std::string_view text) {
    if (!valid_identifier(owner_id, 64U)) {
        throw std::invalid_argument("invalid document owner ID");
    }
    return add_document(shared_collection_, owner_id, title, text);
}

std::string QdrantRagStore::add_user_document(std::string_view user_id,
                                              std::string_view title,
                                              std::string_view text) {
    if (!valid_identifier(user_id, 64U)) {
        throw std::invalid_argument("invalid user ID");
    }
    return add_document(user_collection(user_id), user_id, title, text);
}

std::string QdrantRagStore::add_document(std::string_view collection,
                                        std::string_view owner_id,
                                        std::string_view title,
                                        std::string_view text) {
    if (title.empty() || title.size() > 512U || text.empty() ||
        text.size() > 1024U * 1024U) {
        throw std::invalid_argument("document title and text must be within size limits");
    }
    const std::string document_id = random_id();
    const std::vector<std::string> chunks = split_chunks(text);
    backend_->ensure_collection(collection, vector_dimensions_);
    for (std::size_t index = 0; index < chunks.size(); ++index) {
        const std::vector<float> vector = embedder_->embed(chunks[index]);
        if (vector.size() != vector_dimensions_) {
            throw std::runtime_error("embedder returned an unexpected vector dimension");
        }
        backend_->upsert(
            collection, random_id(), vector,
            Json{{"document_id", document_id},
                 {"chunk_index", index},
                 {"owner_id", owner_id},
                 {"title", title},
                 {"text", chunks[index]}});
    }
    return document_id;
}

std::vector<RagChunk> QdrantRagStore::search(std::string_view user_id,
                                            std::string_view query,
                                            std::size_t limit) {
    if (!valid_identifier(user_id, 64U) || query.empty() || query.size() > 8192U ||
        limit == 0U || limit > 50U) {
        throw std::invalid_argument("RAG query parameters are invalid");
    }
    const std::vector<float> vector = embedder_->embed(query);
    if (vector.size() != vector_dimensions_) {
        throw std::runtime_error("embedder returned an unexpected vector dimension");
    }
    backend_->ensure_collection(shared_collection_, vector_dimensions_);
    backend_->ensure_collection(user_collection(user_id), vector_dimensions_);
    std::vector<RagChunk> results =
        backend_->search(shared_collection_, vector, limit);
    std::vector<RagChunk> private_results =
        backend_->search(user_collection(user_id), vector, limit);
    results.insert(results.end(), private_results.begin(), private_results.end());
    std::stable_sort(results.begin(), results.end(),
                     [](const RagChunk& left, const RagChunk& right) {
                         return left.score > right.score;
                     });
    if (results.size() > limit) {
        results.resize(limit);
    }
    return results;
}

RagDocumentPage QdrantRagStore::list_shared_documents(
    std::string_view cursor, std::size_t point_limit) const {
    return backend_->list_documents(shared_collection_, cursor, point_limit);
}

RagDocumentPage QdrantRagStore::list_user_documents(
    std::string_view user_id, std::string_view cursor,
    std::size_t point_limit) const {
    return backend_->list_documents(user_collection(user_id), cursor, point_limit);
}

bool QdrantRagStore::delete_shared_document(std::string_view document_id) const {
    return backend_->delete_document(shared_collection_, document_id);
}

bool QdrantRagStore::delete_user_document(
    std::string_view user_id, std::string_view document_id) const {
    return backend_->delete_document(user_collection(user_id), document_id);
}

void QdrantRagStore::delete_user_collection(std::string_view user_id) const {
    backend_->delete_collection(user_collection(user_id));
}

const std::string& QdrantRagStore::shared_collection() const {
    return shared_collection_;
}

std::string QdrantRagStore::user_collection(std::string_view user_id) const {
    if (!valid_identifier(user_id, 64U)) {
        throw std::invalid_argument("invalid user ID");
    }
    return "knowledge-user-" + std::string(user_id);
}

std::vector<std::string> QdrantRagStore::split_chunks(std::string_view text) const {
    std::vector<std::string> chunks;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = std::min(start + chunk_bytes_, text.size());
        while (end < text.size() &&
               (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U) {
            --end;
        }
        if (end == start) {
            end = std::min(start + chunk_bytes_, text.size());
            while (end < text.size() &&
                   (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U) {
                ++end;
            }
        }
        chunks.emplace_back(text.substr(start, end - start));
        if (end == text.size()) {
            break;
        }
        start = end - overlap_bytes_;
        while (start > 0U &&
               (static_cast<unsigned char>(text[start]) & 0xc0U) == 0x80U) {
            ++start;
        }
    }
    return chunks;
}

} // namespace hermes
