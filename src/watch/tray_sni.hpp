#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ciel::watch {

enum class TrayState {
    Idle,
    Listening,
    Thinking,
    Alert
};

[[nodiscard]] const char* tray_state_to_string(TrayState st) noexcept;

/// Exposes an org.kde.StatusNotifierItem over session D-Bus (via sd-bus when available)
/// with procedural breathing/pulse ARGB32 orb icons for idle/listening/thinking/alert states.
class StatusNotifierTray {
public:
    using ActivateCallback = std::function<void()>;

    explicit StatusNotifierTray(ActivateCallback on_activate = nullptr);
    ~StatusNotifierTray();

    StatusNotifierTray(const StatusNotifierTray&) = delete;
    StatusNotifierTray& operator=(const StatusNotifierTray&) = delete;

    /// Starts the D-Bus registration and periodic breathing animation thread.
    /// Returns true if connected to the session D-Bus, false if headless/unavailable.
    bool start();
    void stop();

    void set_state(TrayState state, const std::string& tooltip_detail = "");
    [[nodiscard]] TrayState state() const noexcept { return state_.load(); }
    [[nodiscard]] std::string tooltip_detail() const;
    [[nodiscard]] bool is_running() const noexcept { return running_.load(); }

    /// Renders a 24x24 (or `size`x`size`) ARGB32 big-endian orb pixmap for the given state & phase [0, 2*pi).
    [[nodiscard]] static std::vector<uint8_t> render_orb_pixmap(
        TrayState state,
        double phase,
        int size = 24
    );

private:
    void run_loop();

    ActivateCallback on_activate_;
    std::atomic<TrayState> state_{TrayState::Idle};
    std::atomic<bool> state_dirty_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    mutable std::mutex detail_mutex_;
    std::string tooltip_detail_{"Monitoring background sources"};
    std::thread thread_;
};

} // namespace ciel::watch
