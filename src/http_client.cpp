#include "http_client.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <curl/curl.h>
#include <mutex>

namespace ciel {

std::string HttpResponse::header(const std::string& lower_name) const {
    for (const auto& [k, v] : headers) {
        if (k == lower_name) return v;
    }
    return {};
}

namespace {

std::once_flag g_curl_init_flag;

struct HeaderContext {
    int retry_after_seconds = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    bool is_sse_content_type = false;
};

size_t header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    const size_t total = size * nitems;
    auto* ctx = static_cast<HeaderContext*>(userdata);
    if (!ctx || total == 0) return total;

    std::string line(buffer, total);
    if (line.rfind("HTTP/", 0) == 0) {
        // New HTTP response block (e.g., after redirect): reset headers
        ctx->headers.clear();
        ctx->is_sse_content_type = false;
        ctx->retry_after_seconds = 0;
        return total;
    }
    auto colon = line.find(':');
    if (colon == std::string::npos) return total;

    std::string name = line.substr(0, colon);
    for (char& ch : name) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    std::string val = line.substr(colon + 1);
    size_t s = val.find_first_not_of(" \t\r\n");
    if (s != std::string::npos) {
        size_t e = val.find_last_not_of(" \t\r\n");
        val = val.substr(s, e - s + 1);
    } else {
        val.clear();
    }
    ctx->headers.emplace_back(name, val);
    if (name == "content-type") {
        std::string lower_val = val;
        for (char& ch : lower_val) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lower_val.find("text/event-stream") != std::string::npos) {
            ctx->is_sse_content_type = true;
        }
    }
    if (name == "retry-after" && !val.empty()) {
        char* endptr = nullptr;
        long parsed = std::strtol(val.c_str(), &endptr, 10);
        if (endptr != val.c_str() && *endptr == '\0' && parsed > 0) {
            ctx->retry_after_seconds = static_cast<int>(std::min<long>(parsed, 300));
        }
    }
    return total;
}

size_t write_string_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    size_t total = size * nmemb;
    out->append(ptr, total);
    return total;
}

struct SseContext {
    std::string buffer;
    std::string raw_body;
    std::string current_event;
    std::string sse_error;
    bool saw_sse_data = false;
    std::function<void(const std::string&)> on_data;
    std::function<bool()> should_cancel;
    long status = 0;
    CURL* curl = nullptr;
};

void dispatch_sse_line(SseContext* ctx, std::string line) {
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    if (line.empty()) {
        ctx->current_event.clear();
        return;
    }
    if (line.rfind("event:", 0) == 0) {
        std::string ev = line.substr(6);
        if (!ev.empty() && ev.front() == ' ') {
            ev.erase(0, 1);
        }
        ctx->current_event = std::move(ev);
        return;
    }
    if (line.rfind("data:", 0) == 0) {
        ctx->saw_sse_data = true;
        std::string payload = line.substr(5);
        if (!payload.empty() && payload.front() == ' ') {
            payload.erase(0, 1);
        }
        if (ctx->current_event == "error" && ctx->sse_error.empty()) {
            ctx->sse_error = payload;
        }
        if (ctx->on_data) {
            ctx->on_data(payload);
        }
    }
}

size_t write_sse_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<SseContext*>(userdata);
    if (ctx->should_cancel && ctx->should_cancel()) {
        return 0; // abort transfer
    }
    if (ctx->status == 0 && ctx->curl) {
        curl_easy_getinfo(ctx->curl, CURLINFO_RESPONSE_CODE, &ctx->status);
    }
    size_t total = size * nmemb;
    if (ctx->status >= 400) {
        ctx->raw_body.append(ptr, total);
        return total;
    }

    ctx->buffer.append(ptr, total);
    size_t pos = 0;
    while (true) {
        size_t nl = ctx->buffer.find('\n', pos);
        if (nl == std::string::npos) {
            break;
        }
        std::string line = ctx->buffer.substr(pos, nl - pos);
        pos = nl + 1;
        dispatch_sse_line(ctx, std::move(line));
    }
    if (pos > 0) {
        ctx->buffer.erase(0, pos);
    }
    return total;
}

int xfer_info_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto* should_cancel = static_cast<const std::function<bool()>*>(clientp);
    if (should_cancel && *should_cancel && (*should_cancel)()) {
        return 1; // abort
    }
    return 0;
}

} // namespace

HttpClient::HttpClient() {
    std::call_once(g_curl_init_flag, []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

HttpClient::~HttpClient() {
    std::lock_guard<std::mutex> lock(mu_);
    if (curl_handle_) {
        curl_easy_cleanup(static_cast<CURL*>(curl_handle_));
        curl_handle_ = nullptr;
    }
}

void HttpClient::set_bearer_token(std::string token) {
    std::lock_guard<std::mutex> lock(mu_);
    bearer_token_ = std::move(token);
}

void HttpClient::set_extra_headers(std::vector<std::string> headers) {
    std::lock_guard<std::mutex> lock(mu_);
    extra_headers_ = std::move(headers);
}

void* HttpClient::ensure_curl_handle() {
    if (!curl_handle_) {
        curl_handle_ = curl_easy_init();
    } else {
        curl_easy_reset(static_cast<CURL*>(curl_handle_));
    }
    return curl_handle_;
}

::curl_slist* HttpClient::build_headers(bool is_post, bool is_sse) const {
    ::curl_slist* headers = nullptr;
    if (is_post) {
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, is_sse ? "Accept: text/event-stream" : "Accept: application/json");
    }
    if (!bearer_token_.empty()) {
        std::string auth = "Authorization: Bearer " + bearer_token_;
        headers = curl_slist_append(headers, auth.c_str());
    }
    for (const auto& h : extra_headers_) {
        if (!h.empty()) {
            headers = curl_slist_append(headers, h.c_str());
        }
    }
    return headers;
}

HttpResponse HttpClient::get(const std::string& url, long timeout_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    HttpResponse resp;
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }
    HeaderContext hctx;
    struct curl_slist* headers = build_headers(/*is_post=*/false, /*is_sse=*/false);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    if (headers) {
        curl_slist_free_all(headers);
    }
    return resp;
}

HttpResponse HttpClient::http_delete(const std::string& url, long timeout_ms) {
    std::lock_guard<std::mutex> lock(mu_);
    HttpResponse resp;
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }
    HeaderContext hctx;
    struct curl_slist* headers = build_headers(/*is_post=*/false, /*is_sse=*/false);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    if (headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    if (headers) {
        curl_slist_free_all(headers);
    }
    return resp;
}

HttpResponse HttpClient::post_form(
    const std::string& url,
    const std::string& form_body,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) {
    HttpResponse resp;
    if (should_cancel && should_cancel()) {
        resp.error = "Cancelled";
        return resp;
    }
    std::lock_guard<std::mutex> lock(mu_);
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }
    HeaderContext hctx;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    headers = curl_slist_append(headers, "Accept: application/json");
    if (!bearer_token_.empty()) {
        std::string auth = "Authorization: Bearer " + bearer_token_;
        headers = curl_slist_append(headers, auth.c_str());
    }
    for (const auto& h : extra_headers_) {
        if (!h.empty()) {
            headers = curl_slist_append(headers, h.c_str());
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, form_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(form_body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    if (should_cancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &should_cancel);
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = (should_cancel && should_cancel()) ? "Cancelled" : curl_easy_strerror(res);
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    curl_slist_free_all(headers);
    return resp;
}

HttpResponse HttpClient::post_json(
    const std::string& url,
    const std::string& json_body,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) {
    HttpResponse resp;
    if (should_cancel && should_cancel()) {
        resp.error = "Cancelled";
        return resp;
    }
    std::lock_guard<std::mutex> lock(mu_);
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    HeaderContext hctx;
    struct curl_slist* headers = build_headers(/*is_post=*/true, /*is_sse=*/false);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    if (should_cancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &should_cancel);
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        if (should_cancel && should_cancel()) {
            resp.error = "Cancelled";
        } else {
            resp.error = curl_easy_strerror(res);
        }
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    curl_slist_free_all(headers);
    return resp;
}

HttpResponse HttpClient::post_multipart(
    const std::string& url,
    const std::vector<MultipartField>& fields,
    const std::vector<MultipartFile>& files,
    long timeout_ms,
    const std::function<bool()>& should_cancel
) {
    HttpResponse resp;
    if (should_cancel && should_cancel()) {
        resp.error = "Cancelled";
        return resp;
    }
    std::lock_guard<std::mutex> lock(mu_);
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    HeaderContext hctx;
    struct curl_slist* headers = build_headers(/*is_post=*/false, /*is_sse=*/false);
    curl_mime* mime = curl_mime_init(curl);
    if (!mime) {
        if (headers) curl_slist_free_all(headers);
        resp.error = "Failed to initialize CURL MIME";
        return resp;
    }

    for (const auto& f : fields) {
        curl_mimepart* part = curl_mime_addpart(mime);
        curl_mime_name(part, f.name.c_str());
        curl_mime_data(part, f.value.data(), f.value.size());
    }
    for (const auto& file : files) {
        curl_mimepart* part = curl_mime_addpart(mime);
        curl_mime_name(part, file.field_name.c_str());
        curl_mime_data(part, file.data.data(), file.data.size());
        if (!file.filename.empty()) {
            curl_mime_filename(part, file.filename.c_str());
        }
        if (!file.mime_type.empty()) {
            curl_mime_type(part, file.mime_type.c_str());
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    if (headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    if (should_cancel) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &should_cancel);
    }
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 3000L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        if (should_cancel && should_cancel()) {
            resp.error = "Cancelled";
        } else {
            resp.error = curl_easy_strerror(res);
        }
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    curl_mime_free(mime);
    if (headers) {
        curl_slist_free_all(headers);
    }
    return resp;
}

HttpResponse HttpClient::post_sse(
    const std::string& url,
    const std::string& json_body,
    const std::function<void(const std::string& data)>& on_data,
    const std::function<bool()>& should_cancel,
    long timeout_ms
) {
    HttpResponse resp;
    if (should_cancel && should_cancel()) {
        resp.error = "Cancelled";
        return resp;
    }
    std::lock_guard<std::mutex> lock(mu_);
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    SseContext ctx;
    ctx.on_data = on_data;
    ctx.should_cancel = should_cancel;
    ctx.curl = curl;
    HeaderContext hctx;

    struct curl_slist* headers = build_headers(/*is_post=*/true, /*is_sse=*/true);

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_sse_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx.should_cancel);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    // Abort stalled SSE streams that emit 0 bytes for 120s instead of hanging indefinitely.
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 120L);
    if (timeout_ms > 0) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    }
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    if (res == CURLE_OK && ctx.status < 400 && !ctx.buffer.empty()) {
        if (ctx.buffer.rfind("data:", 0) == 0 || ctx.buffer.rfind("event:", 0) == 0) {
            dispatch_sse_line(&ctx, std::move(ctx.buffer));
        } else if (!ctx.saw_sse_data) {
            ctx.raw_body = std::move(ctx.buffer);
        }
    }
    resp.body = std::move(ctx.raw_body);
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    if (res != CURLE_OK) {
        if (res == CURLE_ABORTED_BY_CALLBACK || res == CURLE_WRITE_ERROR) {
            if (should_cancel && should_cancel()) {
                resp.error = "Cancelled";
            } else {
                resp.error = curl_easy_strerror(res);
            }
        } else {
            resp.error = curl_easy_strerror(res);
        }
    } else if (!ctx.sse_error.empty()) {
        if (resp.body.empty()) {
            resp.body = ctx.sse_error;
        }
        if (resp.status >= 200 && resp.status < 300) {
            resp.error = ctx.sse_error;
        }
    }
    curl_slist_free_all(headers);
    return resp;
}

HttpResponse HttpClient::post_json_or_sse(
    const std::string& url,
    const std::string& json_body,
    const std::function<void(const std::string& data)>& on_data,
    const std::function<bool()>& should_cancel,
    long timeout_ms
) {
    HttpResponse resp;
    if (should_cancel && should_cancel()) {
        resp.error = "Cancelled";
        return resp;
    }
    std::lock_guard<std::mutex> lock(mu_);
    CURL* curl = static_cast<CURL*>(ensure_curl_handle());
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    struct HybridContext {
        HeaderContext* hctx = nullptr;
        SseContext sse;
        std::string raw_json;
    };
    HeaderContext hctx;
    HybridContext hybrid;
    hybrid.hctx = &hctx;
    hybrid.sse.on_data = on_data;
    hybrid.sse.should_cancel = should_cancel;
    hybrid.sse.curl = curl;

    auto write_hybrid_cb = [](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
        auto* hc = static_cast<HybridContext*>(userdata);
        if (hc->sse.should_cancel && hc->sse.should_cancel()) {
            return 0;
        }
        if (hc->sse.status == 0 && hc->sse.curl) {
            curl_easy_getinfo(hc->sse.curl, CURLINFO_RESPONSE_CODE, &hc->sse.status);
        }
        if (hc->hctx && hc->hctx->is_sse_content_type && hc->sse.status >= 200 && hc->sse.status < 300) {
            return write_sse_cb(ptr, size, nmemb, &hc->sse);
        }
        size_t total = size * nmemb;
        hc->raw_json.append(ptr, total);
        return total;
    };

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "Accept: application/json, text/event-stream");
    if (!bearer_token_.empty()) {
        std::string auth = "Authorization: Bearer " + bearer_token_;
        headers = curl_slist_append(headers, auth.c_str());
    }
    for (const auto& h : extra_headers_) {
        if (!h.empty()) {
            headers = curl_slist_append(headers, h.c_str());
        }
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, static_cast<size_t (*)(char*, size_t, size_t, void*)>(write_hybrid_cb));
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &hybrid);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xfer_info_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &hybrid.sse.should_cancel);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
    if (timeout_ms > 0) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    }
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    CURLcode res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &resp.status);
    if (hctx.is_sse_content_type) {
        if (res == CURLE_OK && hybrid.sse.status < 400 && !hybrid.sse.buffer.empty()) {
            if (hybrid.sse.buffer.rfind("data:", 0) == 0 || hybrid.sse.buffer.rfind("event:", 0) == 0) {
                dispatch_sse_line(&hybrid.sse, std::move(hybrid.sse.buffer));
            } else if (!hybrid.sse.saw_sse_data) {
                hybrid.sse.raw_body = std::move(hybrid.sse.buffer);
            }
        }
        resp.body = std::move(hybrid.sse.raw_body);
    } else {
        resp.body = std::move(hybrid.raw_json);
    }
    resp.retry_after_seconds = hctx.retry_after_seconds;
    resp.headers = std::move(hctx.headers);
    if (res != CURLE_OK) {
        if (should_cancel && should_cancel()) {
            resp.error = "Cancelled";
        } else {
            resp.error = curl_easy_strerror(res);
        }
    } else if (!hybrid.sse.sse_error.empty()) {
        if (resp.body.empty()) resp.body = hybrid.sse.sse_error;
        if (resp.status >= 200 && resp.status < 300) resp.error = hybrid.sse.sse_error;
    }
    curl_slist_free_all(headers);
    return resp;
}

} // namespace ciel
