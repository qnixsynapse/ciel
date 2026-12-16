#pragma once

#include "http_client.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ciel::engine {

struct HfModelSummary {
    std::string id;
    uint64_t downloads = 0;
    uint64_t likes = 0;
    std::string last_modified;
    std::vector<std::string> tags;
};

struct HfFileEntry {
    std::string path;
    uint64_t size_bytes = 0;
    bool is_mmproj = false;
    std::string quant_hint;
};

struct LocalGgufModel {
    std::string path;        // Path to main .gguf (or 00001-of-NNNNN shard)
    std::string filename;
    std::string repo_hint;   // Parent folder relative to models_dir
    std::string mmproj_path; // Companion mmproj if present in same folder
    uint64_t size_bytes = 0;
    std::string quant_hint;
};

struct DownloadProgress {
    uint64_t bytes_downloaded = 0;
    uint64_t total_bytes = 0;
    double speed_bytes_per_sec = 0.0;
};

[[nodiscard]] std::string extract_quant_hint(const std::string& filename);

[[nodiscard]] std::vector<HfModelSummary> search_hf_gguf_models(
    HttpClient& http,
    const std::string& query,
    int limit = 25,
    std::string* out_error = nullptr
);

[[nodiscard]] std::vector<HfFileEntry> list_hf_repo_gguf_files(
    HttpClient& http,
    const std::string& repo_id,
    const std::string& hf_token = "",
    std::string* out_error = nullptr
);

bool download_hf_file(
    const std::string& repo_id,
    const std::string& file_path,
    const std::string& dest_dir,
    const std::string& hf_token,
    const std::function<void(const DownloadProgress&)>& on_progress,
    const std::function<bool()>& should_cancel,
    std::string* out_saved_path = nullptr,
    std::string* out_error = nullptr
);

[[nodiscard]] std::vector<LocalGgufModel> scan_local_gguf_models(const std::string& models_dir);

} // namespace ciel::engine
