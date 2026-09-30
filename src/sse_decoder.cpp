#include "hermes/sse_decoder.hpp"

#include <stdexcept>
#include <utility>

namespace hermes {
namespace {

constexpr std::size_t kMaxBufferedBytes = 1024U * 1024U;

} // namespace

SseDecoder::SseDecoder(EventHandler handler) : handler_(std::move(handler)) {
    if (!handler_) {
        throw std::invalid_argument("SSE event handler must not be empty");
    }
}

void SseDecoder::feed(std::string_view chunk) {
    if (chunk.size() > kMaxBufferedBytes - buffer_.size()) {
        throw std::runtime_error("SSE line exceeded the 1 MiB limit");
    }
    buffer_.append(chunk);

    std::size_t newline = buffer_.find('\n');
    while (newline != std::string::npos) {
        std::string line = buffer_.substr(0, newline);
        buffer_.erase(0, newline + 1U);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        process_line(line);
        newline = buffer_.find('\n');
    }
}

void SseDecoder::finish() {
    if (!buffer_.empty()) {
        process_line(buffer_);
        buffer_.clear();
    }
    dispatch_event();
}

void SseDecoder::process_line(std::string_view line) {
    if (line.empty()) {
        dispatch_event();
        return;
    }
    if (line.front() == ':' || !line.starts_with("data:")) {
        return;
    }

    std::string_view value = line.substr(5U);
    if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1U);
    }
    if (value.size() > kMaxBufferedBytes - data_.size()) {
        throw std::runtime_error("SSE event exceeded the 1 MiB limit");
    }
    if (has_data_) {
        data_.push_back('\n');
    }
    data_.append(value);
    has_data_ = true;
}

void SseDecoder::dispatch_event() {
    if (has_data_) {
        handler_(data_);
        data_.clear();
        has_data_ = false;
    }
}

} // namespace hermes
