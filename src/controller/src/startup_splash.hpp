#pragma once
#include "timetransle/shared/win_handle.hpp"
#include <atomic>
#include <memory>
#include <thread>

namespace timetransle::controller {
struct SplashTrace;

class StartupSplash {
public:
    static constexpr UINT message = WM_APP + 5;
    enum class Signal : WPARAM { primed, opaque, settled, failed };

    static std::unique_ptr<StartupSplash> create(HWND owner);
    ~StartupSplash();

    HWND popup() const { return popup_; }
    int side() const { return side_; }
    HANDLE thread_handle() { return renderer_.native_handle(); }
    void begin() { SetEvent(begin_event_.get()); }
    void window_ready();
    void window_shown();
    void web_painted(bool timeout = false);
    void stop();

private:
    StartupSplash() = default;
    static LRESULT CALLBACK popup_proc(HWND window, UINT msg, WPARAM w, LPARAM l);
    void render(HWND owner, HWND popup);

    HWND popup_{};
    int side_{};
    UINT dpi_{};
    UniqueHandle begin_event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    UniqueHandle stop_event_{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::atomic<bool> web_ready_{false};
    std::atomic<LONGLONG> painted_at_{};
    std::unique_ptr<SplashTrace> trace_;
    std::thread renderer_;
};
} // namespace timetransle::controller
