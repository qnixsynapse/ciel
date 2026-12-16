#pragma once

#include <functional>
#include <mutex>
#include <string>
#include <vector>

struct curl_slist;

namespace ciel {

struct HttpResponse {
    long status = 0;
    std::string body;
    std::string error;
    int retry_after_seconds = 0;

    [[nodiscard]] bool ok() const { return error.empty() && status >= 200 && status < 300; }
};

struct MultipartFile {
    std::string field_name;
    std::string filename;
    std::string mime_type;
    std::string data;
};

struct MultipartField {
    std::string name;
    std::string value;
};

class HttpClient {
public:
    HttpClient();
    ~HttpClient();

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    void set_bearer_token(std::string token);
    void set_extra_headers(std::vector<std::string> headers);

    HttpResponse get(const std::string& url, long timeout_ms = 10000);
    HttpResponse post_json(
        const std::string& url,
        const std::string& json_body,
        long timeout_ms = 60000,
        const std::function<bool()>& should_cancel = nullptr
    );
    HttpResponse post_multipart(
        const std::string& url,
        const std::vector<MultipartField>& fields,
        const std::vector<MultipartFile>& files,
        long timeout_ms = 120000,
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

private:
    ::curl_slist* build_headers(bool is_post, bool is_sse) const;
    void* ensure_curl_handle();

    mutable std::mutex mu_;
    void* curl_handle_ = nullptr; // CURL* (kept opaque in header)
    std::string bearer_token_;
    std::vector<std::string> extra_headers_;
};

} // namespace ciel
