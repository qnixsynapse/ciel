#pragma once

#include "http_client.hpp"
#include "watch/feedback.hpp"
#include "watch/rotating_log.hpp"
#include "watch/watch_config.hpp"
#include "watch/watch_event.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ciel::watch {

enum class TriageAction {
    Ignore,
    DeferToDigest,
    InterruptNow,
    Act
};

[[nodiscard]] const char* triage_action_to_string(TriageAction action) noexcept;
[[nodiscard]] std::optional<TriageAction> triage_action_from_string(std::string_view raw) noexcept;

struct TriageDecision {
    TriageAction action = TriageAction::Ignore;
    std::string reason;
    std::string classifier;       // "user_suppression", "rule", "small_model", "small_model_stub", "policy"
    std::string summary;
    std::string suggested_action; // optional hint for Act / notification buttons
    std::string suppress_pattern{}; // agent-requested suppression pattern (only honored on Ignore)
};

struct TriagedEvent {
    WatchEvent event;
    TriageAction raw_action = TriageAction::Ignore;
    TriageDecision decision;
};

/// Pluggable small-model triage backend (stubbed by default when inference is disabled).
class ITriageModelBackend {
public:
    virtual ~ITriageModelBackend() = default;
    [[nodiscard]] virtual TriageDecision classify(const WatchEvent& ev, const std::string& prompt) = 0;
};

/// Deterministic stub backend: classifies ambiguous events using local salience heuristics
/// without executing any model/GPU inference.
class StubTriageBackend final : public ITriageModelBackend {
public:
    [[nodiscard]] TriageDecision classify(const WatchEvent& ev, const std::string& prompt) override;
};

/// HTTP small-model backend targeting OpenAI-compatible /v1/chat/completions (e.g. llama-server).
/// Only invoked when triage_model_enabled == true and an event passes rule pre-filtering.
class HttpTriageBackend final : public ITriageModelBackend {
public:
    HttpTriageBackend(std::string base_url, std::string model, int timeout_ms = 5000);
    [[nodiscard]] TriageDecision classify(const WatchEvent& ev, const std::string& prompt) override;

private:
    std::string base_url_;
    std::string model_;
    int timeout_ms_;
    ciel::HttpClient http_;
};

/// Interrupt policy evaluator (instant vs digest mode, quiet hours).
class InterruptPolicy {
public:
    [[nodiscard]] static bool parse_hhmm(std::string_view hhmm, int& out_minutes_since_midnight);
    [[nodiscard]] static bool is_quiet_hours(int64_t now_epoch, const WatchConfig& cfg);
    [[nodiscard]] static TriageDecision apply(
        const WatchEvent& ev,
        TriageDecision decision,
        const WatchConfig& cfg,
        int64_t now_epoch
    );
};

/// Full triage pipeline: user suppression -> rule pre-filter -> small-model triage -> interrupt policy -> audit log.
class TriageEngine {
public:
    TriageEngine(
        WatchConfig cfg,
        FeedbackManager* feedback,
        RotatingLog* audit_log,
        std::unique_ptr<ITriageModelBackend> model_backend = nullptr
    );

    void update_config(const WatchConfig& cfg);

    [[nodiscard]] static std::string build_triage_prompt(const WatchEvent& ev);
    [[nodiscard]] static std::optional<TriageDecision> parse_triage_response(std::string_view raw_json_or_text);

    /// Triages a single event and logs the decision + reason to the audit log.
    [[nodiscard]] TriagedEvent triage_one(const WatchEvent& ev, int64_t now_epoch = 0);

    /// Triages a batch of events. Returns immediately with zero model calls when `events` is empty.
    [[nodiscard]] std::vector<TriagedEvent> triage_batch(const std::vector<WatchEvent>& events, int64_t now_epoch = 0);

    [[nodiscard]] uint64_t model_calls_count() const noexcept {
        return model_calls_count_.load();
    }

private:
    [[nodiscard]] std::optional<TriageDecision> rule_pre_filter(const WatchEvent& ev) const;
    void write_audit_entry(const WatchEvent& ev, TriageAction raw_action, const TriageDecision& final_decision, int64_t now_epoch) const;

    WatchConfig cfg_;
    FeedbackManager* feedback_ = nullptr;
    RotatingLog* audit_log_ = nullptr;
    std::unique_ptr<ITriageModelBackend> model_backend_;
    std::atomic<uint64_t> model_calls_count_{0};
};

} // namespace ciel::watch
