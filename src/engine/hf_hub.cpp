#include "hf_hub.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <regex>
#include <unordered_map>

namespace ciel::engine {

namespace fs = std::filesystem;

namespace {

std::string url_encode(const std::string& value) {
    CURL* curl = curl_easy_init();
    if (!curl) return value;
    char* enc = curl_easy_escape(curl, value.c_str(), static_cast<int>(value.size()));
    std::string out = enc ? std::string(enc) : value;
    if (enc) curl_free(enc);
    curl_easy_cleanup(curl);
    return out;
}

std::string resolve_hf_token(const std::string& explicit_token) {
    if (!explicit_token.empty()) return explicit_token;
    if (const char* env = std::getenv("HF_TOKEN")) {
        if (*env) return env;
    }
    return {};
}

bool ends_with_icase(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) return false;
    const size_t off = s.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_mmproj_name(const std::string& name) {
    std::string lower = name;
    for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower.find("mmproj") != std::string::npos;
}

struct DownloadContext {
    std::ofstream* ofs = nullptr;
    uint64_t resume_offset = 0;
    std::function<void(const DownloadProgress&)> on_progress;
    std::function<bool()> should_cancel;
    std::chrono::steady_clock::time_point start_tp;
    std::chrono::steady_clock::time_point last_emit_tp;
};

size_t download_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<DownloadContext*>(userdata);
    const size_t total = size * nmemb;
    if (!ctx || !ctx->ofs || !ctx->ofs->good()) return 0;
    ctx->ofs->write(ptr, static_cast<std::streamsize>(total));
    return ctx->ofs->good() ? total : 0;
}

int download_xfer_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow,
                     curl_off_t /*ultotal*/, curl_off_t /*ulnow*/) {
    auto* ctx = static_cast<DownloadContext*>(clientp);
    if (!ctx) return 0;
    if (ctx->should_cancel && ctx->should_cancel()) {
        return 1; // abort transfer
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - ctx->last_emit_tp >= std::chrono::milliseconds(100)) {
        ctx->last_emit_tp = now;
        if (ctx->on_progress) {
            const double elapsed = std::max(0.001,
                std::chrono::duration<double>(now - ctx->start_tp).count());
            DownloadProgress p;
            p.bytes_downloaded = ctx->resume_offset + static_cast<uint64_t>(std::max<curl_off_t>(0, dlnow));
            p.total_bytes = dltotal > 0
                ? (ctx->resume_offset + static_cast<uint64_t>(dltotal))
                : 0;
            p.speed_bytes_per_sec = static_cast<double>(std::max<curl_off_t>(0, dlnow)) / elapsed;
            ctx->on_progress(p);
        }
    }
    return 0;
}

} // namespace

std::string extract_quant_hint(const std::string& filename) {
    static const std::regex kQuantRe(
        R"((IQ[1-4]_[A-Z0-9_]+|Q[2-8]_[A-Z0-9_]+|BF16|F16|F32|FP16|FP32))",
        std::regex::icase);
    std::smatch m;
    if (std::regex_search(filename, m, kQuantRe)) {
        std::string q = m.str(1);
        for (char& c : q) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        return q;
    }
    return {};
}

std::vector<HfModelSummary> search_hf_gguf_models(
    HttpClient& http,
    const std::string& query,
    int limit,
    std::string* out_error
) {
    std::vector<HfModelSummary> out;
    std::string url = "https://huggingface.co/api/models?filter=gguf&sort=downloads&direction=-1&limit=" +
                      std::to_string(std::clamp(limit, 1, 100));
    if (!query.empty()) {
        url += "&search=" + url_encode(query);
    }

    const HttpResponse resp = http.get(url, 15000);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = resp.error.empty()
                ? ("HTTP " + std::to_string(resp.status) + " from Hugging Face Hub")
                : resp.error;
        }
        return out;
    }

    try {
        const auto j = nlohmann::json::parse(resp.body);
        if (!j.is_array()) return out;
        for (const auto& item : j) {
            if (!item.is_object()) continue;
            HfModelSummary m;
            m.id = item.value("id", "");
            if (m.id.empty()) continue;
            m.downloads = item.value("downloads", uint64_t(0));
            m.likes = item.value("likes", uint64_t(0));
            m.last_modified = item.value("lastModified", "");
            if (item.contains("tags") && item["tags"].is_array()) {
                for (const auto& t : item["tags"]) {
                    if (t.is_string()) m.tags.push_back(t.get<std::string>());
                }
            }
            out.push_back(std::move(m));
        }
    } catch (const std::exception& e) {
        if (out_error) *out_error = e.what();
    }
    return out;
}

std::vector<HfFileEntry> list_hf_repo_gguf_files(
    HttpClient& http,
    const std::string& repo_id,
    const std::string& hf_token,
    std::string* out_error
) {
    std::vector<HfFileEntry> out;
    if (repo_id.empty()) return out;

    const std::string tok = resolve_hf_token(hf_token);
    if (!tok.empty()) {
        http.set_bearer_token(tok);
    }

    const std::string url = "https://huggingface.co/api/models/" + repo_id + "/tree/main?recursive=true";
    const HttpResponse resp = http.get(url, 15000);
    if (!resp.ok()) {
        if (out_error) {
            *out_error = resp.error.empty()
                ? ("HTTP " + std::to_string(resp.status) + " listing repo files")
                : resp.error;
        }
        return out;
    }

    try {
        const auto j = nlohmann::json::parse(resp.body);
        if (!j.is_array()) return out;
        for (const auto& item : j) {
            if (!item.is_object()) continue;
            if (item.value("type", "") != "file") continue;
            const std::string path = item.value("path", "");
            if (!ends_with_icase(path, ".gguf")) continue;

            HfFileEntry f;
            f.path = path;
            if (item.contains("lfs") && item["lfs"].is_object() && item["lfs"].contains("size")) {
                f.size_bytes = item["lfs"].value("size", uint64_t(0));
            } else {
                f.size_bytes = item.value("size", uint64_t(0));
            }
            f.is_mmproj = is_mmproj_name(path);
            f.quant_hint = extract_quant_hint(path);
            out.push_back(std::move(f));
        }
        std::sort(out.begin(), out.end(), [](const HfFileEntry& a, const HfFileEntry& b) {
            if (a.is_mmproj != b.is_mmproj) return !a.is_mmproj;
            return a.path < b.path;
        });
    } catch (const std::exception& e) {
        if (out_error) *out_error = e.what();
    }
    return out;
}

bool download_hf_file(
    const std::string& repo_id,
    const std::string& file_path,
    const std::string& dest_dir,
    const std::string& hf_token,
    const std::function<void(const DownloadProgress&)>& on_progress,
    const std::function<bool()>& should_cancel,
    std::string* out_saved_path,
    std::string* out_error
) {
    if (repo_id.empty() || file_path.empty() || dest_dir.empty()) {
        if (out_error) *out_error = "Invalid download parameters";
        return false;
    }

    std::error_code ec;
    const fs::path final_path = fs::path(dest_dir) / repo_id / fs::path(file_path).filename();
    const fs::path part_path = fs::path(final_path.string() + ".part");
    if (final_path.has_parent_path()) {
        fs::create_directories(final_path.parent_path(), ec);
        if (ec) {
            if (out_error) *out_error = "Failed to create directory: " + ec.message();
            return false;
        }
    }

    uint64_t resume_from = 0;
    if (fs::exists(part_path, ec)) {
        resume_from = fs::file_size(part_path, ec);
        if (ec) resume_from = 0;
    }

    std::ofstream ofs(part_path, resume_from > 0 ? (std::ios::binary | std::ios::app)
                                                 : (std::ios::binary | std::ios::trunc));
    if (!ofs.is_open()) {
        if (out_error) *out_error = "Cannot open file for writing: " + part_path.string();
        return false;
    }

    CURL* curl = curl_easy_init();
    if (!curl) {
        if (out_error) *out_error = "curl_easy_init failed";
        return false;
    }

    const std::string url = "https://huggingface.co/" + repo_id + "/resolve/main/" + file_path;
    const std::string tok = resolve_hf_token(hf_token);
    struct curl_slist* headers = nullptr;
    if (!tok.empty()) {
        headers = curl_slist_append(headers, ("Authorization: Bearer " + tok).c_str());
    }

    DownloadContext ctx;
    ctx.ofs = &ofs;
    ctx.resume_offset = resume_from;
    ctx.on_progress = on_progress;
    ctx.should_cancel = should_cancel;
    ctx.start_tp = std::chrono::steady_clock::now();
    ctx.last_emit_tp = ctx.start_tp;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "ciel-studio/0.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, download_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, download_xfer_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    if (headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    }
    if (resume_from > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(resume_from));
    }

    const CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (headers) curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    ofs.flush();
    ofs.close();

    if (res != CURLE_OK) {
        if (out_error) {
            *out_error = res == CURLE_ABORTED_BY_CALLBACK
                ? "Download cancelled"
                : (std::string(curl_easy_strerror(res)) + " (HTTP " + std::to_string(http_code) + ")");
        }
        return false;
    }

    fs::rename(part_path, final_path, ec);
    if (ec) {
        if (out_error) *out_error = "Failed to finalize file: " + ec.message();
        return false;
    }

    if (out_saved_path) {
        *out_saved_path = final_path.string();
    }
    return true;
}

std::vector<LocalGgufModel> scan_local_gguf_models(const std::string& models_dir) {
    std::vector<LocalGgufModel> out;
    std::error_code ec;
    if (models_dir.empty() || !fs::exists(models_dir, ec)) {
        return out;
    }

    static const std::regex kSplitRe(R"(-([0-9]{5})-of-([0-9]{5})\.gguf$)", std::regex::icase);

    // Map directory -> mmproj path
    std::unordered_map<std::string, std::string> mmproj_by_dir;
    std::vector<fs::path> all_ggufs;

    for (const auto& entry : fs::recursive_directory_iterator(
             models_dir, fs::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const std::string fname = entry.path().filename().string();
        if (!ends_with_icase(fname, ".gguf")) continue;
        if (is_mmproj_name(fname)) {
            const std::string dir_key = entry.path().parent_path().string();
            if (mmproj_by_dir.find(dir_key) == mmproj_by_dir.end()) {
                mmproj_by_dir[dir_key] = entry.path().string();
            }
        } else {
            all_ggufs.push_back(entry.path());
        }
    }

    std::sort(all_ggufs.begin(), all_ggufs.end());

    // Group split shards by stem prefix (only keep shard 00001 as entry, sum sizes)
    std::unordered_map<std::string, size_t> split_index;
    for (const auto& p : all_ggufs) {
        const std::string fname = p.filename().string();
        const uint64_t sz = fs::file_size(p, ec);
        std::smatch m;
        if (std::regex_search(fname, m, kSplitRe)) {
            const int shard_idx = std::atoi(m.str(1).c_str());
            const std::string key = p.parent_path().string() + "/" + fname.substr(0, static_cast<size_t>(m.position(0)));
            auto it = split_index.find(key);
            if (it == split_index.end()) {
                LocalGgufModel lm;
                lm.path = p.string();
                lm.filename = fname;
                lm.repo_hint = fs::relative(p.parent_path(), models_dir, ec).string();
                if (lm.repo_hint == ".") lm.repo_hint.clear();
                auto mm = mmproj_by_dir.find(p.parent_path().string());
                if (mm != mmproj_by_dir.end()) lm.mmproj_path = mm->second;
                lm.size_bytes = sz;
                lm.quant_hint = extract_quant_hint(fname);
                split_index[key] = out.size();
                out.push_back(std::move(lm));
            } else {
                out[it->second].size_bytes += sz;
                if (shard_idx == 1) {
                    out[it->second].path = p.string();
                    out[it->second].filename = fname;
                }
            }
        } else {
            LocalGgufModel lm;
            lm.path = p.string();
            lm.filename = fname;
            lm.repo_hint = fs::relative(p.parent_path(), models_dir, ec).string();
            if (lm.repo_hint == ".") lm.repo_hint.clear();
            auto mm = mmproj_by_dir.find(p.parent_path().string());
            if (mm != mmproj_by_dir.end()) lm.mmproj_path = mm->second;
            lm.size_bytes = sz;
            lm.quant_hint = extract_quant_hint(fname);
            out.push_back(std::move(lm));
        }
    }

    return out;
}

} // namespace ciel::engine
