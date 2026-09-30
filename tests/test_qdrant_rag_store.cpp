#include "hermes/qdrant_rag_store.hpp"
#include "hermes/http_request_client.hpp"
#include "test_support.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>
#include <algorithm>

namespace {

class FakeVectorBackend final : public hermes::IVectorBackend {
public:
    void ensure_collection(std::string_view collection, std::size_t vector_size) override {
        collections.emplace_back(collection);
        configured_vector_size = vector_size;
    }
    void upsert(std::string_view collection, std::string_view point_id,
                const std::vector<float>& vector, const nlohmann::json& payload) override {
        points.push_back(Point{std::string(collection), std::string(point_id), vector, payload});
    }
    std::vector<hermes::RagChunk> search(
        std::string_view collection, const std::vector<float>& vector,
        std::size_t limit) override {
        queries.emplace_back(collection);
        last_query = vector;
        last_limit = limit;
        std::vector<hermes::RagChunk> results;
        for (const Point& point : points) {
            if (point.collection == collection) {
                results.push_back(hermes::RagChunk{
                    point.payload.value("text", ""), 0.9F,
                    point.payload.value("document_id", "")});
            }
        }
        return results;
    }
    hermes::RagDocumentPage list_documents(
        std::string_view collection, std::string_view cursor,
        std::size_t point_limit) const override {
        static_cast<void>(cursor);
        hermes::RagDocumentPage page;
        for (const Point& point : points) {
            if (point.collection == collection && page.documents.size() < point_limit) {
                const std::string id = point.payload.value("document_id", "");
                const auto existing = std::find_if(
                    page.documents.begin(), page.documents.end(),
                    [&id](const hermes::RagDocument& document) {
                        return document.document_id == id;
                    });
                if (existing == page.documents.end()) {
                    page.documents.push_back(
                        hermes::RagDocument{id, point.payload.value("title", "")});
                }
            }
        }
        return page;
    }
    bool delete_document(std::string_view collection,
                         std::string_view document_id) const override {
        return std::any_of(points.begin(), points.end(), [&](const Point& point) {
            return point.collection == collection &&
                   point.payload.value("document_id", "") == document_id;
        });
    }
    void delete_collection(std::string_view collection) const override {
        deleted_collections.emplace_back(collection);
    }

    struct Point {
        std::string collection;
        std::string id;
        std::vector<float> vector;
        nlohmann::json payload;
    };
    std::vector<std::string> collections;
    std::vector<Point> points;
    std::vector<std::string> queries;
    std::vector<float> last_query;
    std::size_t last_limit{0};
    std::size_t configured_vector_size{0};
    mutable std::vector<std::string> deleted_collections;
};

class FakeEmbedder final : public hermes::IEmbedder {
public:
    std::vector<float> embed(std::string_view text) override {
        embedded_text.emplace_back(text);
        return {1.0F, 0.0F, 0.0F, 0.0F};
    }
    std::vector<std::string> embedded_text;
};

class FakeEmbeddingHttpClient final : public hermes::IHttpRequestClient {
public:
    hermes::HttpResult request(
        std::string_view method, std::string_view url,
        const std::vector<std::string>& headers,
        std::string_view body = {}) override {
        methods.emplace_back(method);
        urls.emplace_back(url);
        requests.push_back(headers);
        bodies.emplace_back(body);
        return {200, R"({"data":[{"embedding":[1,0,0,0]}]})"};
    }

    std::vector<std::string> methods;
    std::vector<std::string> urls;
    std::vector<std::vector<std::string>> requests;
    std::vector<std::string> bodies;
};

} // namespace

HERMES_TEST(rag_store_separates_shared_and_per_user_collections) {
    auto backend = std::make_shared<FakeVectorBackend>();
    auto embedder = std::make_shared<FakeEmbedder>();
    hermes::QdrantRagStore rag(backend, embedder, "knowledge-global", 4, 64, 8);

    const auto shared = rag.add_shared_document(
        "admin-1", "Shared procedure", "All users can find this shared procedure.");
    const auto personal = rag.add_user_document(
        "user-7", "Private note", "Only user seven can retrieve this note.");
    const auto results = rag.search("user-7", "how do I proceed", 5);

    HERMES_REQUIRE(!shared.empty());
    HERMES_REQUIRE(!personal.empty());
    HERMES_REQUIRE(backend->collections.size() >= 2U);
    HERMES_REQUIRE(std::find(backend->collections.begin(), backend->collections.end(),
                             "knowledge-global") != backend->collections.end());
    if (std::find(backend->collections.begin(), backend->collections.end(),
                  "knowledge-user-user-7") == backend->collections.end()) {
        std::string names;
        for (const std::string& name : backend->collections) {
            names += "[" + name + "]";
        }
        throw std::runtime_error("private collection not ensured: " + names);
    }
    HERMES_REQUIRE_EQ(backend->queries.size(), 2U);
    HERMES_REQUIRE_EQ(backend->queries[0], "knowledge-global");
    HERMES_REQUIRE_EQ(backend->queries[1], "knowledge-user-user-7");
    HERMES_REQUIRE_EQ(results.size(), 2U);
    HERMES_REQUIRE_EQ(backend->configured_vector_size, 4U);
}

HERMES_TEST(rag_store_rejects_invalid_user_collection_names) {
    auto backend = std::make_shared<FakeVectorBackend>();
    auto embedder = std::make_shared<FakeEmbedder>();
    hermes::QdrantRagStore rag(backend, embedder, "knowledge-global", 4, 64, 8);
    bool rejected = false;
    try {
        static_cast<void>(rag.add_user_document("../other", "title", "private data"));
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
    HERMES_REQUIRE(backend->collections.empty());
}

HERMES_TEST(rag_store_scopes_document_management_to_the_selected_collection) {
    auto backend = std::make_shared<FakeVectorBackend>();
    auto embedder = std::make_shared<FakeEmbedder>();
    hermes::QdrantRagStore rag(backend, embedder, "knowledge-global", 4, 64, 8);
    const std::string shared =
        rag.add_shared_document("admin-1", "Shared title", "Shared content.");
    const std::string private_id =
        rag.add_user_document("user-7", "Private title", "Private content.");

    const auto documents = rag.list_user_documents("user-7", "", 20);
    HERMES_REQUIRE_EQ(documents.documents.size(), 1U);
    HERMES_REQUIRE_EQ(documents.documents[0].document_id, private_id);
    HERMES_REQUIRE_EQ(documents.documents[0].title, "Private title");
    HERMES_REQUIRE(rag.delete_user_document("user-7", private_id));
    HERMES_REQUIRE(!rag.delete_user_document("user-8", private_id));
    HERMES_REQUIRE(rag.delete_shared_document(shared));
    rag.delete_user_collection("user-7");
    HERMES_REQUIRE_EQ(backend->deleted_collections.size(), 1U);
    HERMES_REQUIRE_EQ(backend->deleted_collections[0],
                      "knowledge-user-user-7");
}

HERMES_TEST(embedder_uses_only_the_explicitly_configured_provider_credential) {
    auto client = std::make_shared<FakeEmbeddingHttpClient>();
    hermes::OpenAICompatibleEmbedder embedder(
        client, "https://provider.example.test/v1", "embedding-model", "", 4);
    static_cast<void>(embedder.embed("before provider setup"));
    HERMES_REQUIRE(std::none_of(
        client->requests[0].begin(), client->requests[0].end(),
        [](const std::string& header) {
            return header.starts_with("Authorization:");
        }));

    embedder.set_api_key("test-only-new-provider-key");
    static_cast<void>(embedder.embed("after provider setup"));
    HERMES_REQUIRE(std::any_of(
        client->requests[1].begin(), client->requests[1].end(),
        [](const std::string& header) {
            return header == "Authorization: Bearer test-only-new-provider-key";
        }));

    embedder.set_api_key({});
    static_cast<void>(embedder.embed("provider key removed"));
    HERMES_REQUIRE(std::none_of(
        client->requests[2].begin(), client->requests[2].end(),
        [](const std::string& header) {
            return header.starts_with("Authorization:");
        }));

    hermes::OpenAICompatibleEmbedder local_embedder(
        client, "http://localhost:11434/v1", "local-model", "", 4);
    bool rejected = false;
    try {
        local_embedder.set_api_key("test-only-new-provider-key");
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    HERMES_REQUIRE(rejected);
}
