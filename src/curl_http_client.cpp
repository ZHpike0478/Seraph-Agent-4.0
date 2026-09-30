#include "hermes/curl_http_client.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <exception>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace hermes {
namespace {

class CurlGlobal {
public:
    CurlGlobal() {
        const CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
        if (result != CURLE_OK) {
            throw std::runtime_error("initialize libcurl: " +
                                     std::string(curl_easy_strerror(result)));
        }
    }

    ~CurlGlobal() {
        curl_global_cleanup();
    }

    CurlGlobal(const CurlGlobal&) = delete;
    CurlGlobal& operator=(const CurlGlobal&) = delete;
};

CurlGlobal& curl_global() {
    static CurlGlobal global;
    return global;
}

struct TransferContext {
    const std::function<void(std::string_view)>* on_chunk;
    std::exception_ptr callback_error;
};

struct ResponseContext {
    std::string body;
    bool overflow{false};
};

std::size_t receive_chunk(char* data, std::size_t size, std::size_t count,
                          void* user_data) noexcept {
    if (size != 0U && count > std::numeric_limits<std::size_t>::max() / size) {
        return 0U;
    }
    const std::size_t bytes = size * count;
    auto& context = *static_cast<TransferContext*>(user_data);
    try {
        (*context.on_chunk)(std::string_view(data, bytes));
    } catch (...) {
        context.callback_error = std::current_exception();
        return 0U;
    }
    return bytes;
}

std::size_t receive_response(char* data, std::size_t size, std::size_t count,
                             void* user_data) noexcept {
    constexpr std::size_t max_response_bytes = 4U * 1024U * 1024U;
    if (size != 0U && count > std::numeric_limits<std::size_t>::max() / size) {
        return 0U;
    }
    const std::size_t bytes = size * count;
    auto& response = *static_cast<ResponseContext*>(user_data);
    if (bytes > max_response_bytes - std::min(response.body.size(), max_response_bytes)) {
        response.overflow = true;
        return 0U;
    }
    response.body.append(data, bytes);
    return bytes;
}

class CurlHandle {
public:
    CurlHandle() : handle_(curl_easy_init()) {
        if (handle_ == nullptr) {
            throw std::runtime_error("create libcurl request");
        }
    }
    ~CurlHandle() {
        curl_easy_cleanup(handle_);
    }
    CURL* get() const {
        return handle_;
    }

private:
    CURL* handle_;
};

class CurlHeaders {
public:
    ~CurlHeaders() {
        curl_slist_free_all(headers_);
    }

    void add(const std::string& value) {
        curl_slist* next = curl_slist_append(headers_, value.c_str());
        if (next == nullptr) {
            throw std::runtime_error("allocate libcurl headers");
        }
        headers_ = next;
    }

    curl_slist* get() const {
        return headers_;
    }

private:
    curl_slist* headers_{nullptr};
};

void check_option(CURL* handle, CURLoption option, const char* value) {
    const CURLcode result = curl_easy_setopt(handle, option, value);
    if (result != CURLE_OK) {
        throw std::runtime_error("configure libcurl request: " +
                                 std::string(curl_easy_strerror(result)));
    }
}

} // namespace

HttpResponse CurlHttpClient::post_stream(
    std::string_view url, const std::vector<std::string>& headers,
    std::string_view body,
    const std::function<void(std::string_view)>& on_chunk) {
    static_cast<void>(curl_global());
    if (url.empty() || !on_chunk) {
        throw std::invalid_argument("HTTP URL and streaming callback are required");
    }

    CurlHandle request;
    CurlHeaders request_headers;
    for (const std::string& header : headers) {
        request_headers.add(header);
    }
    TransferContext context{&on_chunk, nullptr};
    CURL* handle = request.get();
    const std::string url_string(url);
    const std::string body_string(body);

    check_option(handle, CURLOPT_URL, url_string.c_str());
    check_option(handle, CURLOPT_POSTFIELDS, body_string.c_str());
    if (curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                         static_cast<curl_off_t>(body_string.size())) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, request_headers.get()) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive_chunk) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, &context) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT, 15L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_TIMEOUT, 300L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK) {
        throw std::runtime_error("configure libcurl streaming options");
    }

    const CURLcode result = curl_easy_perform(handle);
    if (context.callback_error != nullptr) {
        std::rethrow_exception(context.callback_error);
    }
    if (result != CURLE_OK) {
        throw std::runtime_error("HTTP request failed: " +
                                 std::string(curl_easy_strerror(result)));
    }
    long status_code = 0;
    if (curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status_code) != CURLE_OK) {
        throw std::runtime_error("read HTTP response status");
    }
    return HttpResponse{status_code};
}

HttpResult CurlHttpClient::request(
    std::string_view method, std::string_view url,
    const std::vector<std::string>& headers, std::string_view body) {
    return request_with_timeout(method, url, headers, body,
                                std::chrono::seconds(60));
}

HttpResult CurlHttpClient::request_with_timeout(
    std::string_view method, std::string_view url,
    const std::vector<std::string>& headers, std::string_view body,
    std::chrono::seconds timeout) {
    static_cast<void>(curl_global());
    if (url.empty() || method.empty() || timeout <= std::chrono::seconds::zero()) {
        throw std::invalid_argument(
            "HTTP method, URL, and positive timeout are required");
    }
    if (!url.starts_with("http://") && !url.starts_with("https://")) {
        throw std::invalid_argument("HTTP URL must use HTTP or HTTPS");
    }

    CurlHandle request;
    CurlHeaders request_headers;
    for (const std::string& header : headers) {
        request_headers.add(header);
    }
    ResponseContext response;
    CURL* handle = request.get();
    const std::string url_string(url);
    const std::string method_string(method);
    const std::string body_string(body);
    check_option(handle, CURLOPT_URL, url_string.c_str());
    if (curl_easy_setopt(handle, CURLOPT_CUSTOMREQUEST, method_string.c_str()) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_PROTOCOLS_STR, "http,https") != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_HTTPHEADER, request_headers.get()) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, receive_response) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_WRITEDATA, &response) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_CONNECTTIMEOUT,
                         std::min(5L, static_cast<long>(timeout.count()))) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_TIMEOUT,
                         static_cast<long>(timeout.count())) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_NOSIGNAL, 1L) != CURLE_OK ||
        curl_easy_setopt(handle, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK) {
        throw std::runtime_error("configure libcurl request options");
    }
    if (!body.empty() &&
        (curl_easy_setopt(handle, CURLOPT_POSTFIELDS, body_string.c_str()) != CURLE_OK ||
         curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE,
                          static_cast<curl_off_t>(body_string.size())) != CURLE_OK)) {
        throw std::runtime_error("configure libcurl request body");
    }

    const CURLcode result = curl_easy_perform(handle);
    if (result != CURLE_OK) {
        if (response.overflow) {
            throw std::runtime_error("HTTP response exceeded the 4 MiB limit");
        }
        throw std::runtime_error("HTTP request failed: " +
                                 std::string(curl_easy_strerror(result)));
    }
    long status_code = 0;
    if (curl_easy_getinfo(handle, CURLINFO_RESPONSE_CODE, &status_code) != CURLE_OK) {
        throw std::runtime_error("read HTTP response status");
    }
    return HttpResult{status_code, std::move(response.body)};
}

} // namespace hermes
