#pragma once

#include <cstddef>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace ciel {

struct ThreadSlotMetadata {
    std::string thread_id;
    std::string filename;
    std::string model;
    std::string provider;
    std::string base_url;
    std::string reasoning_effort;
    size_t message_count = 0;
    std::string prefix_hash;
    int estimated_tokens = 0;
    int n_saved_tokens = 0;
    int slot_id = 0;
    long long id_task = -1;
    bool server_reports_slot_tokens = false;
    bool local_file_verified = false;
    int64_t saved_at = 0;
};

struct SlotOwnerInfo {
    std::string owner_id;
    std::string owner_kind;
    int slot_id = -1;
    int64_t updated_at = 0;
    uint64_t seq = 0;
};

class SlotStateStore {
public:
    SlotStateStore(std::string memory_dir, std::string slot_save_path_override = "");

    void set_slot_save_path_override(std::string path);
    [[nodiscard]] const std::string& memory_dir() const { return memory_dir_; }
    [[nodiscard]] const std::string& slot_save_path_override() const { return slot_save_path_override_; }

    [[nodiscard]] std::string metadata_dir() const;
    [[nodiscard]] static std::string slot_filename_for_thread(const std::string& thread_id);
    [[nodiscard]] std::string metadata_path_for_thread(const std::string& thread_id) const;
    [[nodiscard]] static std::string compute_prefix_hash(
        const std::vector<nlohmann::json>& messages,
        size_t count
    );

    bool save_metadata(const ThreadSlotMetadata& meta) const;
    [[nodiscard]] std::optional<ThreadSlotMetadata> load_metadata(const std::string& thread_id) const;
    void invalidate_thread(const std::string& thread_id) const;

    [[nodiscard]] bool is_metadata_valid_for(
        const ThreadSlotMetadata& meta,
        const std::string& thread_id,
        const std::string& model,
        const std::string& provider,
        const std::string& base_url,
        const std::string& reasoning_effort,
        const std::vector<nlohmann::json>& messages
    ) const;

    uint64_t claim_slot_owner(
        const std::string& base_url,
        const std::string& model,
        const std::string& owner_id,
        const std::string& owner_kind,
        int slot_id = -1
    ) const;

    [[nodiscard]] std::optional<SlotOwnerInfo> current_slot_owner(
        const std::string& base_url,
        const std::string& model
    ) const;

private:
    [[nodiscard]] static std::string thread_slug_key(const std::string& thread_id);
    [[nodiscard]] static std::string ledger_key(const std::string& base_url, const std::string& model);
    [[nodiscard]] std::string ledger_path() const;

    std::string memory_dir_;
    std::string slot_save_path_override_;
};

} // namespace ciel
