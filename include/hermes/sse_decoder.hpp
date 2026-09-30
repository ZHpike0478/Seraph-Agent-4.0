#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace hermes {

class SseDecoder {
public:
    using EventHandler = std::function<void(std::string_view)>;

    explicit SseDecoder(EventHandler handler);
    void feed(std::string_view chunk);
    void finish();

private:
    void process_line(std::string_view line);
    void dispatch_event();

    EventHandler handler_;
    std::string buffer_;
    std::string data_;
    bool has_data_{false};
};

} // namespace hermes
