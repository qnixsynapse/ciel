#include "watch/triage.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <nlohmann/json.hpp>
#include <sstream>

namespace ciel::watch {

namespace {

std::string to_lower_copy(std::string_view sv) {
    std::string out(sv);
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

bool contains_any_icase(std::string_view haystack, std::initializer_list<std::string_view> needles) {
    const std::string lower = to_lower_copy(haystack);
    for (std::string_view n : needles) {
        if (lower.find(n) != std::string::npos) return true;
    }
    return false;
}

std::string trim_copy(std::string_view sv) {
    const size_t first = sv.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) return {};
    const size_t last = sv.find_last_not_of(" \t\r\n");
    return std::string(sv.substr(first, last - first + 1));
}

} // namespace

const char* triage_action_to_string(TriageAction action) noexcept {
    switch (action) {
        case TriageAction::Ignore: return "ignore";
        case TriageAction::DeferToDigest: return "defer-to-digest";
        case TriageAction::InterruptNow: return "interrupt-now";
        case TriageAction::Act: return "act";
    }
    return "ignore";
}

std::optional<TriageAction> triage_action_from_string(std::string_view raw) noexcept {
    const std::string lower = to_lower_copy(trim_copy(raw));
    if (lower == "ignore" || lower == "drop" || lower == "no_op") return TriageAction::Ignore;
    if (lower == "defer-to-digest" || lower == "defer" || lower == "digest") return TriageAction::DeferToDigest;
    if (lower == "interrupt-now" || lower == "interrupt" || lower == "notify") return TriageAction::InterruptNow;
    if (lower == "act" || lower == "wake") return TriageAction::Act;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// StubTriageBackend
// ---------------------------------------------------------------------------

TriageDecision StubTriageBackend::classify(const WatchEvent& ev, const std::string& /*prompt*/) {
    TriageDecision d;
    d.classifier = "small_model_stub";
    d.summary = ev.text.size() > 140 ? (ev.text.substr(0, 137) + "...") : ev.text;

    if (ev.severity_hint == SeverityHint::Critical ||
        contains_any_icase(ev.text, {"panic", "oom", "out of memory", "segfault", "fatal", "disk full", "corrupt"})) {
        d.action = TriageAction::InterruptNow;
        d.reason = "Stub small-model triage: critical/urgent failure indicators detected";
        d.suggested_action = "open";
        return d;
    }

    if (ev.severity_hint == SeverityHint::Error ||
        contains_any_icase(ev.text, {"error", "failed", "exception", "crash", "unreachable"})) {
        if (ev.source == "jobs" || ev.source == "systemd" || ev.source == "engine") {
            d.action = TriageAction::Act;
            d.reason = "Stub small-model triage: actionable service/job error";
            d.suggested_action = "retry";
        } else {
            d.action = TriageAction::InterruptNow;
            d.reason = "Stub small-model triage: error-severity event merits immediate notification";
            d.suggested_action = "open";
        }
        return d;
    }

    if (ev.severity_hint == SeverityHint::Warn ||
        contains_any_icase(ev.text, {"warn", "timeout", "slow", "retry", "degraded"})) {
        d.action = TriageAction::DeferToDigest;
        d.reason = "Stub small-model triage: non-urgent warning batched into digest";
        return d;
    }

    if (contains_any_icase(ev.text, {"heartbeat", "keepalive", "healthcheck ok", "ping ok"})) {
        d.action = TriageAction::Ignore;
        d.reason = "Stub small-model triage: routine heartbeat noise ignored";
        return d;
    }

    d.action = TriageAction::DeferToDigest;
    d.reason = "Stub small-model triage: informational event deferred to digest";
    return d;
}

// ---------------------------------------------------------------------------
// HttpTriageBackend
// ---------------------------------------------------------------------------

HttpTriageBackend::HttpTriageBackend(std::string base_url, std::string model, int timeout_ms)
    : base_url_(std::move(base_url))
    , model_(std::move(model))
    , timeout_ms_(std::max(500, timeout_ms)) {
    while (!base_url_.empty() && base_url_.back() == '/') {
        base_url_.pop_back();
    }
}

TriageDecision HttpTriageBackend::classify(const WatchEvent& ev, const std::string& prompt) {
    if (base_url_.empty()) {
        StubTriageBackend fallback;
        auto d = fallback.classify(ev, prompt);
        d.reason += " (no triage URL configured)";
        return d;
    }

    nlohmann::json req = {
        {"messages", nlohmann::json::array({
            {{"role", "system"}, {"content", "You are a concise event triage classifier. Reply with valid JSON only."}},
            {{"role", "user"}, {"content", prompt}}
        })},
        {"stream", false},
        {"temperature", 0.0},
        {"max_tokens", 160}
    };
    if (!model_.empty()) {
        req["model"] = model_;
    }

    const auto resp = http_.post_json(base_url_ + "/v1/chat/completions", req.dump(), timeout_ms_);
    if (!resp.ok()) {
        StubTriageBackend fallback;
        auto d = fallback.classify(ev, prompt);
        d.reason += " (small-model endpoint unavailable: fallback)";
        return d;
    }

    try {
        auto j = nlohmann::json::parse(resp.body);
        std::string content;
        if (j.contains("choices") && j["choices"].is_array() && !j["choices"].empty()) {
            const auto& msg = j["choices"][0]["message"];
            if (msg.is_object() && msg.contains("content") && msg["content"].is_string()) {
                content = msg["content"].get<std::string>();
            }
        }
        if (auto parsed = TriageEngine::parse_triage_response(content)) {
            parsed->classifier = "small_model";
            return *parsed;
        }
    } catch (...) {}

    StubTriageBackend fallback;
    auto d = fallback.classify(ev, prompt);
    d.reason += " (unparseable small-model response: fallback)";
    return d;
}

// ---------------------------------------------------------------------------
// InterruptPolicy
// ---------------------------------------------------------------------------

bool InterruptPolicy::parse_hhmm(std::string_view hhmm, int& out_minutes_since_midnight) {
    int h = -1;
    int m = -1;
    if (std::sscanf(std::string(hhmm).c_str(), "%2d:%2d", &h, &m) != 2) {
        return false;
    }
    if (h < 0 || h > 23 || m < 0 || m > 59) {
        return false;
    }
    out_minutes_since_midnight = h * 60 + m;
    return true;
}

bool InterruptPolicy::is_quiet_hours(int64_t now_epoch, const WatchConfig& cfg) {
    if (!cfg.quiet_hours_enabled) return false;
    int start_min = 0;
    int end_min = 0;
    if (!parse_hhmm(cfg.quiet_hours_start, start_min) || !parse_hhmm(cfg.quiet_hours_end, end_min)) {
        return false;
    }
    if (start_min == end_min) return false;

    const std::time_t t = static_cast<std::time_t>(now_epoch);
    std::tm tm_local{};
    localtime_r(&t, &tm_local);
    const int cur_min = tm_local.tm_hour * 60 + tm_local.tm_min;

    if (start_min < end_min) {
        return cur_min >= start_min && cur_min < end_min;
    }
    // Overnight window (e.g., 22:00 -> 07:00)
    return cur_min >= start_min || cur_min < end_min;
}

TriageDecision InterruptPolicy::apply(
    const WatchEvent& ev,
    TriageDecision decision,
    const WatchConfig& cfg,
    int64_t now_epoch
) {
    if (decision.action != TriageAction::InterruptNow) {
        return decision;
    }

    if (cfg.interrupt_mode == InterruptMode::Digest) {
        decision.action = TriageAction::DeferToDigest;
        decision.reason += " (policy: deferred by digest interrupt_mode)";
        return decision;
    }

    if (is_quiet_hours(now_epoch, cfg)) {
        const bool bypass = cfg.quiet_hours_allow_critical && (ev.severity_hint == SeverityHint::Critical);
        if (!bypass) {
            decision.action = TriageAction::DeferToDigest;
            decision.reason += " (policy: deferred by quiet hours)";
        }
    }
    return decision;
}

// ---------------------------------------------------------------------------
// TriageEngine
// ---------------------------------------------------------------------------

TriageEngine::TriageEngine(
    WatchConfig cfg,
    FeedbackManager* feedback,
    RotatingLog* audit_log,
    std::unique_ptr<ITriageModelBackend> model_backend
)
    : cfg_(std::move(cfg))
    , feedback_(feedback)
    , audit_log_(audit_log)
    , model_backend_(std::move(model_backend)) {
    if (!model_backend_) {
        if (cfg_.triage_model_enabled) {
            model_backend_ = std::make_unique<HttpTriageBackend>(
                cfg_.triage_llama_url, cfg_.triage_model, cfg_.triage_timeout_ms);
        } else {
            model_backend_ = std::make_unique<StubTriageBackend>();
        }
    }
}

void TriageEngine::update_config(const WatchConfig& cfg) {
    cfg_ = cfg;
}

std::string TriageEngine::build_triage_prompt(const WatchEvent& ev) {
    std::ostringstream oss;
    oss << "Classify this event for a proactive desktop assistant.\n"
        << "Choose exactly one action: ignore | defer-to-digest | interrupt-now | act\n"
        << "Return strict JSON: {\"action\": \"...\", \"reason\": \"...\", \"summary\": \"...\", \"suppress\": \"...\"}\n"
        << "\"suppress\" is optional and only valid with action \"ignore\": for a recurring nuisance event, set it to a\n"
        << "short case-insensitive substring pattern so future matching events are auto-ignored without re-triage.\n\n"
        << "Event:\n"
        << "- source: " << ev.source << "\n"
        << "- severity_hint: " << severity_to_string(ev.severity_hint) << "\n"
        << "- ts: " << format_epoch_iso(ev.ts) << "\n"
        << "- collapsed_count: " << ev.collapsed_count << "\n"
        << "- text: " << ev.text << "\n";
    return oss.str();
}

std::optional<TriageDecision> TriageEngine::parse_triage_response(std::string_view raw_json_or_text) {
    const std::string raw = trim_copy(raw_json_or_text);
    if (raw.empty()) return std::nullopt;
    const size_t first_brace = raw.find('{');
    const size_t last_brace = raw.rfind('}');
    if (first_brace == std::string::npos || last_brace == std::string::npos || last_brace < first_brace) {
        return std::nullopt;
    }
    try {
        const auto j = nlohmann::json::parse(raw.substr(first_brace, last_brace - first_brace + 1));
        if (!j.is_object()) return std::nullopt;
        const auto act = triage_action_from_string(j.value("action", ""));
        if (!act.has_value()) return std::nullopt;
        TriageDecision d;
        d.action = *act;
        d.reason = trim_copy(j.value("reason", "classified by triage model"));
        d.summary = trim_copy(j.value("summary", ""));
        d.suggested_action = trim_copy(j.value("suggested_action", ""));
        d.suppress_pattern = trim_copy(j.value("suppress", ""));
        if (d.reason.empty()) d.reason = "classified by triage model";
        return d;
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<TriageDecision> TriageEngine::rule_pre_filter(const WatchEvent& ev) const {
    if (trim_copy(ev.text).empty()) {
        return TriageDecision{TriageAction::Ignore, "Empty event text ignored", "rule", "", ""};
    }

    if (contains_any_icase(ev.text, {"[no_op]", "keepalive", "heartbeat ok"})) {
        return TriageDecision{TriageAction::Ignore, "Routine heartbeat noise pre-filtered", "rule", ev.text, ""};
    }

    if (cfg_.triage_mode == TriageMode::SmallModel) {
        // Defer classification to small model backend (except noise/suppression already checked).
        return std::nullopt;
    }

    if (ev.source == "reminders" || ev.source == "calendar") {
        return TriageDecision{
            TriageAction::InterruptNow,
            "Scheduled reminder due/fired requires immediate notification",
            "rule",
            ev.text,
            "open"
        };
    }

    if (ev.severity_hint == SeverityHint::Critical) {
        return TriageDecision{
            TriageAction::InterruptNow,
            "Critical severity event requires immediate interrupt",
            "rule",
            ev.text,
            "open"
        };
    }

    if (ev.source == "systemd" && ev.severity_hint == SeverityHint::Error) {
        return TriageDecision{
            TriageAction::InterruptNow,
            "Systemd unit failure detected",
            "rule",
            ev.text,
            "retry"
        };
    }

    if (ev.source == "engine") {
        if (ev.severity_hint == SeverityHint::Error) {
            return TriageDecision{
                TriageAction::InterruptNow,
                "Inference engine became unreachable",
                "rule",
                ev.text,
                "retry"
            };
        }
        return TriageDecision{
            TriageAction::DeferToDigest,
            "Inference engine recovery noted for digest",
            "rule",
            ev.text,
            ""
        };
    }

    if (ev.source == "jobs") {
        const bool ok = ev.metadata.value("ok", ev.severity_hint == SeverityHint::Info);
        if (!ok) {
            return TriageDecision{
                TriageAction::Act,
                "Background job failed; waking agent to inspect",
                "rule",
                ev.text,
                "open"
            };
        }
        if (ev.metadata.value("wake_on_complete", false)) {
            return TriageDecision{
                TriageAction::Act,
                "Watched background job completed wake condition",
                "rule",
                ev.text,
                "open"
            };
        }
        return TriageDecision{
            TriageAction::DeferToDigest,
            "Routine background job completion deferred to digest",
            "rule",
            ev.text,
            ""
        };
    }

    if (cfg_.triage_mode == TriageMode::RulesOnly) {
        if (ev.severity_hint == SeverityHint::Error) {
            return TriageDecision{
                TriageAction::InterruptNow,
                "Rules-only policy: error event interrupts immediately",
                "rule",
                ev.text,
                "open"
            };
        }
        if (ev.severity_hint == SeverityHint::Warn) {
            return TriageDecision{
                TriageAction::DeferToDigest,
                "Rules-only policy: warning event deferred to digest",
                "rule",
                ev.text,
                ""
            };
        }
        return TriageDecision{
            TriageAction::Ignore,
            "Rules-only policy: low-severity info event ignored",
            "rule",
            ev.text,
            ""
        };
    }

    // Hybrid mode: ambiguous log/journal/custom events fall through to small-model triage.
    return std::nullopt;
}

void TriageEngine::write_audit_entry(
    const WatchEvent& ev,
    TriageAction raw_action,
    const TriageDecision& final_decision,
    int64_t now_epoch
) const {
    if (!audit_log_) return;
    nlohmann::json entry = {
        {"ts", now_epoch},
        {"ts_iso", format_epoch_iso(now_epoch)},
        {"event_id", ev.id},
        {"source", ev.source},
        {"severity_hint", severity_to_string(ev.severity_hint)},
        {"collapsed_count", ev.collapsed_count},
        {"text", ev.text},
        {"raw_action", triage_action_to_string(raw_action)},
        {"final_action", triage_action_to_string(final_decision.action)},
        {"reason", final_decision.reason},
        {"classifier", final_decision.classifier},
        {"summary", final_decision.summary}
    };
    if (!final_decision.suppress_pattern.empty()) {
        entry["suppress"] = final_decision.suppress_pattern;
    }
    (void)audit_log_->append_line(entry.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

TriagedEvent TriageEngine::triage_one(const WatchEvent& ev, int64_t now_epoch) {
    if (now_epoch <= 0) {
        now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }

    TriageDecision decision;
    if (feedback_) {
        if (auto rule = feedback_->match(ev)) {
            decision.action = TriageAction::Ignore;
            decision.classifier = "user_suppression";
            decision.reason = "Suppressed by user correction rule '" + rule->pattern + "'";
            decision.summary = ev.text;
            write_audit_entry(ev, decision.action, decision, now_epoch);
            return TriagedEvent{ev, decision.action, decision};
        }
    }

    if (auto pre = rule_pre_filter(ev)) {
        decision = std::move(*pre);
    } else {
        model_calls_count_.fetch_add(1);
        const std::string prompt = build_triage_prompt(ev);
        decision = model_backend_->classify(ev, prompt);
        if (decision.summary.empty()) {
            decision.summary = ev.text;
        }
    }

    const TriageAction raw_action = decision.action;
    decision = InterruptPolicy::apply(ev, std::move(decision), cfg_, now_epoch);
    write_audit_entry(ev, raw_action, decision, now_epoch);
    if (decision.action == TriageAction::Ignore && !decision.suppress_pattern.empty() && feedback_) {
        feedback_->add_suppression(
            decision.suppress_pattern, ev.source,
            "agent triage suppression: " + decision.reason);
    }
    return TriagedEvent{ev, raw_action, std::move(decision)};
}

std::vector<TriagedEvent> TriageEngine::triage_batch(const std::vector<WatchEvent>& events, int64_t now_epoch) {
    std::vector<TriagedEvent> results;
    if (events.empty()) {
        // Explicit early return: zero inference/work when queue is empty.
        return results;
    }
    if (now_epoch <= 0) {
        now_epoch = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    results.reserve(events.size());
    for (const auto& ev : events) {
        results.push_back(triage_one(ev, now_epoch));
    }
    return results;
}

} // namespace ciel::watch
