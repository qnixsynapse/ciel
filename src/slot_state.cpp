#include "slot_state.hpp"
#include "memory.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/file.h>
#include <unistd.h>

namespace ciel {

namespace fs = std::filesystem;

namespace {

uint64_t fnv1a_64(const std::string& s, uint64_t seed) {
    uint64_t h = seed;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string format_hex64(uint64_t v) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

bool write_json_atomic_file(const fs::path& p, const nlohmann::json& j) {
    std::error_code ec;
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path(), ec);
        if (ec) return false;
    }
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp(p.string() + ".tmp." + std::to_string(nonce));
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        const std::string text = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
        ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
        ofs.flush();
        if (!ofs.good()) {
            fs::remove(tmp, ec);
            return false;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool read_json_file(const fs::path& p, nlohmann::json& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    try {
        out = nlohmann::json::parse(ifs);
        return out.is_object();
    } catch (...) {
        return false;
    }
}

} // namespace

SlotStateStore::SlotStateStore(std::string memory_dir, std::string slot_save_path_override)
    : memory_dir_(std::move(memory_dir)),
      slot_save_path_override_(std::move(slot_save_path_override)) {}

void SlotStateStore::set_slot_save_path_override(std::string path) {
    slot_save_path_override_ = std::move(path);
}

std::string SlotStateStore::thread_slug_key(const std::string& thread_id) {
    std::string slug = MemoryStore::sanitize_slug(thread_id);
    if (slug.empty()) return "";
    if (slug.size() > 160) {
        const uint64_t h = fnv1a_64(thread_id, 14695981039346656037ULL);
        slug = slug.substr(0, 151) + "_" + format_hex64(h).substr(0, 8);
    }
    return slug;
}

std::string SlotStateStore::metadata_dir() const {
    if (!slot_save_path_override_.empty()) {
        return slot_save_path_override_;
    }
    if (!memory_dir_.empty()) {
        return (fs::path(memory_dir_) / "slot_states").string();
    }
    return "";
}

std::string SlotStateStore::slot_filename_for_thread(const std::string& thread_id) {
    const std::string slug = thread_slug_key(thread_id);
    if (slug.empty()) return "";
    return "ciel_" + slug + ".state";
}

std::string SlotStateStore::metadata_path_for_thread(const std::string& thread_id) const {
    const std::string dir = metadata_dir();
    const std::string slug = thread_slug_key(thread_id);
    if (dir.empty() || slug.empty()) return "";
    return (fs::path(dir) / ("ciel_" + slug + ".meta.json")).string();
}

std::string SlotStateStore::compute_prefix_hash(
    const std::vector<nlohmann::json>& messages,
    size_t count
) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9e3779b97f4a7c15ULL;
    const size_t limit = std::min(count, messages.size());
    for (size_t i = 0; i < limit; ++i) {
        std::string dumped = messages[i].dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        dumped.push_back('\0');
        h1 = fnv1a_64(dumped, h1);
        h2 = fnv1a_64(dumped, h2 ^ 0x517cc1b727220a95ULL);
    }
    return format_hex64(h1) + format_hex64(h2);
}

bool SlotStateStore::save_metadata(const ThreadSlotMetadata& meta) const {
    const std::string path = metadata_path_for_thread(meta.thread_id);
    if (path.empty()) return false;
    nlohmann::json j = {
        {"version", 1},
        {"thread_id", meta.thread_id},
        {"filename", meta.filename},
        {"model", meta.model},
        {"provider", meta.provider},
        {"base_url", meta.base_url},
        {"reasoning_effort", meta.reasoning_effort},
        {"message_count", meta.message_count},
        {"prefix_hash", meta.prefix_hash},
        {"estimated_tokens", meta.estimated_tokens},
        {"n_saved_tokens", meta.n_saved_tokens},
        {"slot_id", meta.slot_id},
        {"id_task", meta.id_task},
        {"server_reports_slot_tokens", meta.server_reports_slot_tokens},
        {"local_file_verified", meta.local_file_verified},
        {"saved_at", meta.saved_at}
    };
    return write_json_atomic_file(fs::path(path), j);
}

std::optional<ThreadSlotMetadata> SlotStateStore::load_metadata(const std::string& thread_id) const {
    const std::string path = metadata_path_for_thread(thread_id);
    if (path.empty()) return std::nullopt;
    nlohmann::json j;
    if (!read_json_file(fs::path(path), j)) {
        return std::nullopt;
    }
    ThreadSlotMetadata meta;
    meta.thread_id = j.value("thread_id", "");
    meta.filename = j.value("filename", "");
    meta.model = j.value("model", "");
    meta.provider = j.value("provider", "");
    meta.base_url = j.value("base_url", "");
    meta.reasoning_effort = j.value("reasoning_effort", "");
    meta.message_count = j.value("message_count", size_t{0});
    meta.prefix_hash = j.value("prefix_hash", "");
    meta.estimated_tokens = j.value("estimated_tokens", 0);
    meta.n_saved_tokens = j.value("n_saved_tokens", 0);
    meta.slot_id = j.value("slot_id", 0);
    meta.id_task = j.value("id_task", -1LL);
    meta.server_reports_slot_tokens = j.value("server_reports_slot_tokens", false);
    meta.local_file_verified = j.value("local_file_verified", false);
    meta.saved_at = j.value("saved_at", int64_t{0});
    if (meta.thread_id.empty() || meta.filename.empty() || meta.prefix_hash.empty() || meta.message_count == 0) {
        return std::nullopt;
    }
    return meta;
}

void SlotStateStore::invalidate_thread(const std::string& thread_id) const {
    std::error_code ec;
    const std::string meta_path = metadata_path_for_thread(thread_id);
    if (!meta_path.empty()) {
        fs::remove(meta_path, ec);
    }
    if (!slot_save_path_override_.empty()) {
        const std::string fname = slot_filename_for_thread(thread_id);
        if (!fname.empty()) {
            fs::remove(fs::path(slot_save_path_override_) / fname, ec);
        }
    }
}

bool SlotStateStore::is_metadata_valid_for(
    const ThreadSlotMetadata& meta,
    const std::string& thread_id,
    const std::string& model,
    const std::string& provider,
    const std::string& base_url,
    const std::string& reasoning_effort,
    const std::vector<nlohmann::json>& messages
) const {
    if (thread_id.empty() || meta.thread_id != thread_id) return false;
    if (meta.filename != slot_filename_for_thread(thread_id)) return false;
    if (model.empty() || meta.model != model) return false;
    if (meta.provider != provider || meta.base_url != base_url) return false;
    if (meta.reasoning_effort != reasoning_effort) return false;
    if (meta.message_count == 0 || messages.size() < meta.message_count) return false;
    if (compute_prefix_hash(messages, meta.message_count) != meta.prefix_hash) return false;
    if (meta.local_file_verified && !slot_save_path_override_.empty()) {
        std::error_code ec;
        if (!fs::exists(fs::path(slot_save_path_override_) / meta.filename, ec)) {
            return false;
        }
    }
    return true;
}

std::string SlotStateStore::ledger_key(const std::string& base_url, const std::string& model) {
    std::string url = base_url;
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return MemoryStore::sanitize_slug(url) + "__" + MemoryStore::model_key_for(model);
}

std::string SlotStateStore::ledger_path() const {
    if (memory_dir_.empty()) return "";
    return (fs::path(memory_dir_) / "slot_ledger.json").string();
}

uint64_t SlotStateStore::claim_slot_owner(
    const std::string& base_url,
    const std::string& model,
    const std::string& owner_id,
    const std::string& owner_kind,
    int slot_id
) const {
    const std::string path = ledger_path();
    if (path.empty() || owner_id.empty()) return 0;

    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);

    const std::string lock_path = path + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    nlohmann::json root = nlohmann::json::object();
    (void)read_json_file(fs::path(path), root);
    if (!root.contains("slots") || !root["slots"].is_object()) {
        root["slots"] = nlohmann::json::object();
    }

    const std::string key = ledger_key(base_url, model);
    uint64_t prev_seq = 0;
    if (root["slots"].contains(key) && root["slots"][key].is_object()) {
        prev_seq = root["slots"][key].value("seq", uint64_t{0});
    }
    const uint64_t next_seq = prev_seq + 1;
    root["slots"][key] = {
        {"owner_id", owner_id},
        {"owner_kind", owner_kind},
        {"slot_id", slot_id},
        {"updated_at", static_cast<int64_t>(std::time(nullptr))},
        {"seq", next_seq}
    };
    (void)write_json_atomic_file(fs::path(path), root);

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return next_seq;
}

std::optional<SlotOwnerInfo> SlotStateStore::current_slot_owner(
    const std::string& base_url,
    const std::string& model
) const {
    const std::string path = ledger_path();
    if (path.empty()) return std::nullopt;

    const std::string lock_path = path + ".lock";
    int lfd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
    if (lfd >= 0) {
        ::flock(lfd, LOCK_EX);
    }

    std::optional<SlotOwnerInfo> out;
    nlohmann::json root;
    if (read_json_file(fs::path(path), root) &&
        root.contains("slots") && root["slots"].is_object()) {
        const std::string key = ledger_key(base_url, model);
        if (root["slots"].contains(key) && root["slots"][key].is_object()) {
            const auto& entry = root["slots"][key];
            SlotOwnerInfo info;
            info.owner_id = entry.value("owner_id", "");
            info.owner_kind = entry.value("owner_kind", "");
            info.slot_id = entry.value("slot_id", -1);
            info.updated_at = entry.value("updated_at", int64_t{0});
            info.seq = entry.value("seq", uint64_t{0});
            if (!info.owner_id.empty()) {
                out = std::move(info);
            }
        }
    }

    if (lfd >= 0) {
        ::flock(lfd, LOCK_UN);
        ::close(lfd);
    }
    return out;
}

} // namespace ciel
