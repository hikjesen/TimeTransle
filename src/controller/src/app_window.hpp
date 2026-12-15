#pragma once
#include "hook_client.hpp"
#include "shortcut_manager.hpp"
#include "software_launcher.hpp"
#include "startup_splash.hpp"
#include <wrl.h>
#include <WebView2.h>
#include <nlohmann/json.hpp>

namespace timetransle::controller {
struct TargetIdentity {
    std::uint32_t pid;
    std::uint64_t creation_time;
    bool enable_savestate{};
};

class AppWindow {
public:
    AppWindow(HINSTANCE instance, int show_command, std::optional<TargetIdentity> elevated_target);
    int run();
private:
    static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l);
    LRESULT handle_message(UINT message, WPARAM w, LPARAM l);
    void initialize_webview();
    void configure_webview();
    bool register_webview_handlers();
    void handle_web_message(ICoreWebView2WebMessageReceivedEventArgs* args);
    void dispatch(const nlohmann::json& message);
    void fail_webview(std::wstring_view message);
    void fail_webview_runtime(std::wstring_view message);
    void resize_webview() const;
    void show_window();
    void try_prepare_window();
    void window_painted(bool timeout);
    void finish_startup(bool animate);
    void paint_native_status() const;
    void post(const nlohmann::json& message);
    void post_status();
    void post_settings();
    void save_placement();
    void attach(TargetIdentity identity, LaunchContext launch_context = {});
    void launch_software(std::string path);
    void handle_slot(std::string_view action, std::size_t slot);
    void end_session(bool graceful);
    void relaunch_elevated();
    void apply_status(StatusPacket packet);
    void handle_shortcut(size_t action);
    void request_scan();
    void scan_loop(std::stop_token stop);
    void scan_processes(std::stop_token scan);
    void enqueue_scan(std::stop_token scan, nlohmann::json message);
    void deliver_updates();

    HINSTANCE instance_;
    int show_command_;
    HWND window_{};
    std::unique_ptr<StartupSplash> splash_;
    std::wstring document_uri_;
    bool plate_opaque_{};
    bool web_ready_{};
    bool window_shown_{};
    bool web_painted_{};
    bool dial_settled_{};
    bool startup_complete_{};
    bool closing_{};
    std::optional<TargetIdentity> elevated_target_;
    SettingsStore store_;
    AppSettings settings_{store_.load()};
    ShortcutManager shortcuts_;
    std::optional<std::filesystem::path> ui_directory_;
    Microsoft::WRL::ComPtr<ICoreWebView2Controller> webview_controller_;
    Microsoft::WRL::ComPtr<ICoreWebView2> webview_;
    std::wstring native_status_;
    std::optional<ProcessInfo> target_;
    UniqueHandle target_process_;
    std::string state_{"idle"};
    StatusPacket status_{};
    std::size_t active_slot_{};
    SavestateSnapshotView savestate_view_{};
    bool enable_savestate_{};
    HookClient client_;

    std::mutex updates_mutex_;
    std::optional<StatusPacket> latest_status_;
    std::optional<SavestateSnapshotView> latest_savestate_;
    std::optional<LaunchResult> launch_result_;
    std::deque<nlohmann::json> scan_updates_;
    std::condition_variable_any scan_changed_;
    std::stop_source scan_cancel_;
    bool scan_requested_{};
    std::jthread scanner_;
    std::jthread launcher_;
};
} // namespace timetransle::controller
