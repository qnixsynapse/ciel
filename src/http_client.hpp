#pragma once

#include <functional>
#include <string>

namespace tenso {

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;

    bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    HttpResponse get(const std::string& url, long timeout_ms = 10000);
    HttpResponse post_json(
        const std::string& url,
        const std::string& json_body,
        long timeout_ms = 60000,
        const std::function<bool()>& should_cancel = nullptr
    );

    // Streams SSE events ("data: <payload>") line-by-line.
    // Returns HttpResponse with status and error (if any); body contains raw non-SSE error body if status >= 400.
    HttpResponse post_sse(
        const std::string& url,
        const std::string& json_body,
        const std::function<void(const std::string& data)>& on_data,
        const std::function<bool()>& should_cancel = nullptr,
        long timeout_ms = 0
    );
};

} // namespace tenso
