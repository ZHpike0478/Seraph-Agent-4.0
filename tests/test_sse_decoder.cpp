#include "hermes/sse_decoder.hpp"
#include "test_support.hpp"

#include <string>
#include <vector>

HERMES_TEST(sse_decoder_handles_chunk_boundaries_and_done_marker) {
    std::vector<std::string> events;
    hermes::SseDecoder decoder([&events](std::string_view event) {
        events.emplace_back(event);
    });

    decoder.feed("data: {\"choices\":[{\"delta\":{\"content\":\"hel");
    decoder.feed("lo\"}}]}\r\n\r\ndata: [DONE]\r\n\r\n");
    decoder.finish();

    HERMES_REQUIRE_EQ(events.size(), 2U);
    HERMES_REQUIRE_EQ(events[0], "{\"choices\":[{\"delta\":{\"content\":\"hello\"}}]}");
    HERMES_REQUIRE_EQ(events[1], "[DONE]");
}

HERMES_TEST(sse_decoder_ignores_comments_and_non_data_fields) {
    std::vector<std::string> events;
    hermes::SseDecoder decoder([&events](std::string_view event) {
        events.emplace_back(event);
    });

    decoder.feed(": keepalive\nid: 7\ndata: first\ndata: second\n\n");
    decoder.finish();

    HERMES_REQUIRE_EQ(events.size(), 1U);
    HERMES_REQUIRE_EQ(events[0], "first\nsecond");
}
