#include "app_window.hpp"
#include "process_icon.hpp"
#include "timetransle/controller/resource_ids.h"
#include "timetransle/shared/log.hpp"
#include <algorithm>
#include <charconv>
#include <commdlg.h>
#include <dwmapi.h>
#include <format>
#include <shellapi.h>
#include <shlobj.h>

namespace timetransle::controller {
namespace {
using Json = nlohmann::json;
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

constexpr wchar_t window_class_name[] = L"TimeTransle.Controller.Window";
constexpr wchar_t window_title[] = L"TimeTransle";
constexpr wchar_t virtual_host[] = L"app.timetransle.local";
constexpr wchar_t start_document[] =
    L"https://app.timetransle.local/index.html";
constexpr wchar_t webview2_download_page[] =
    L"https://developer.microsoft.com/microsoft-edge/webview2/";
constexpr UINT_PTR target_monitor_timer = 1;
constexpr UINT_PTR paint_timeout_timer = 2;
constexpr UINT target_monitor_period_ms = 250;
constexpr UINT worker_update = WM_APP + 3;
constexpr UINT pick_launch_executable = WM_APP + 4;
constexpr int minimum_window_size = 320;
constexpr int maximum_window_size = 440;
struct CoTaskMemStringDeleter {
    void operator()(wchar_t* value) const noexcept {
        CoTaskMemFree(value);
    }
};

using CoTaskMemString = std::unique_ptr<wchar_t, CoTaskMemStringDeleter>;

void terminate_suspended_process(const std::uint32_t pid, UniqueHandle& main_thread) {
    if (!main_thread.valid()) return;
    const auto process_id = pid ? pid : GetProcessIdOfThread(main_thread.get());
    UniqueHandle process(OpenProcess(PROCESS_TERMINATE, FALSE, process_id));
    if (process.valid()) TerminateProcess(process.get(), 1);
    main_thread.reset();
}

[[nodiscard]] std::optional<std::filesystem::path> executable_path() {
    std::wstring buffer(32'768, L'\0');
    const auto length = GetModuleFileNameW(
        nullptr,
        buffer.data(),
        static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return std::nullopt;
    }
    buffer.resize(length);
    return std::filesystem::path{buffer};
}
[[nodiscard]] int scale_for_dpi(
    const int logical_value,
    const UINT dpi) noexcept {
    return MulDiv(logical_value, static_cast<int>(dpi), 96);
}
void enforce_square_resize(
    const WPARAM edge,
    RECT& bounds) noexcept {
    const auto width = bounds.right - bounds.left;
    const auto height = bounds.bottom - bounds.top;

    switch (edge) {
        case WMSZ_LEFT:
        case WMSZ_RIGHT:
            bounds.bottom = bounds.top + width;
            break;
        case WMSZ_TOP:
        case WMSZ_BOTTOM:
            bounds.right = bounds.left + height;
            break;
        case WMSZ_TOPLEFT: {
            const auto size = std::max(width, height);
            bounds.left = bounds.right - size;
            bounds.top = bounds.bottom - size;
            break;
        }
        case WMSZ_TOPRIGHT: {
            const auto size = std::max(width, height);
            bounds.right = bounds.left + size;
            bounds.top = bounds.bottom - size;
            break;
        }
        case WMSZ_BOTTOMLEFT: {
            const auto size = std::max(width, height);
            bounds.left = bounds.right - size;
            bounds.bottom = bounds.top + size;
            break;
        }
        case WMSZ_BOTTOMRIGHT: {
            const auto size = std::max(width, height);
            bounds.right = bounds.left + size;
            bounds.bottom = bounds.top + size;
            break;
        }
        default:
            break;
    }
}

[[nodiscard]] std::optional<std::wstring> user_data_directory() {
    PWSTR raw_path = nullptr;
    if (FAILED(SHGetKnownFolderPath(
            FOLDERID_LocalAppData,
            KF_FLAG_CREATE,
            nullptr,
            &raw_path))) {
        return std::nullopt;
    }
    const CoTaskMemString local_app_data{raw_path};
    const auto directory =
        std::filesystem::path{local_app_data.get()} /
        L"TimeTransle" /
        L"WebView2";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
        return std::nullopt;
    }
    return directory.wstring();
}
std::string utf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), length, nullptr, 0, nullptr, nullptr);
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), length, result.data(), size, nullptr, nullptr);
    return result;
}
Json process_json(const ProcessInfo& process) {
    return {{"pid", process.pid}, {"creationTime", std::to_string(process.creation_time)},
            {"name", utf8(process.name)}, {"windowTitle", utf8(process.window_title)},
            {"arch", process.machine == MachineType::x64 ? "x64" : "x86"}};
}
const char* effect_name(EffectState effect) {
    switch (effect) {
        case EffectState::applied: return "applied";
        case EffectState::pending: return "pending";
        case EffectState::degraded: return "degraded";
        default: return "failed";
    }
}
} // namespace

AppWindow::AppWindow(HINSTANCE instance, int show_command, std::optional<TargetIdentity> elevated_target)
    : instance_(instance), show_command_(show_command), elevated_target_(elevated_target) {}

int AppWindow::run() {
    const auto large_icon = static_cast<HICON>(LoadImageW(
        instance_,
        MAKEINTRESOURCEW(IDI_TIMETRANSLE),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXICON),
        GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR | LR_SHARED));
    const auto small_icon = static_cast<HICON>(LoadImageW(
        instance_,
        MAKEINTRESOURCEW(IDI_TIMETRANSLE),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR | LR_SHARED));

    WNDCLASSEXW window_class{
        .cbSize = sizeof(WNDCLASSEXW),
        .style = CS_HREDRAW | CS_VREDRAW,
        .lpfnWndProc = &AppWindow::window_proc,
        .hInstance = instance_,
        .hIcon = large_icon,
        .hCursor = LoadCursorW(nullptr, IDC_ARROW),
        .hbrBackground = reinterpret_cast<HBRUSH>(
            GetStockObject(BLACK_BRUSH)),
        .lpszClassName = window_class_name,
        .hIconSm = small_icon,
    };
    if (RegisterClassExW(&window_class) == 0) {
        return 10;
    }
    const auto& placement = settings_.window;
    const auto physical_size = scale_for_dpi(placement.size, GetDpiForSystem());
    RECT bounds{placement.x, placement.y, placement.x + physical_size, placement.y + physical_size};
    const bool restore = placement.valid && MonitorFromRect(&bounds, MONITOR_DEFAULTTONULL);
    const int left = restore ? placement.x : CW_USEDEFAULT;
    const int top = restore ? placement.y : CW_USEDEFAULT;
    window_ = CreateWindowExW(
        0,
        window_class_name,
        window_title,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU |
            WS_MINIMIZEBOX | WS_THICKFRAME,
        left,
        top,
        physical_size,
        physical_size,
        nullptr,
        nullptr,
        instance_,
        this);
    if (window_ == nullptr) {
        return 11;
    }
    SendMessageW(
        window_,
        WM_SETICON,
        ICON_BIG,
        reinterpret_cast<LPARAM>(large_icon));
    SendMessageW(
        window_,
        WM_SETICON,
        ICON_SMALL,
        reinterpret_cast<LPARAM>(small_icon));
    if (!shortcuts_.install(window_, settings_.shortcuts)) log_line("controller", "Shortcuts unavailable");
    scanner_ = std::jthread([this](std::stop_token stop) { scan_loop(stop); });
    const DWORD no_border = DWMWA_COLOR_NONE;
    DwmSetWindowAttribute(window_, DWMWA_BORDER_COLOR, &no_border, sizeof(no_border));
    const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_ROUND;
    DwmSetWindowAttribute(window_, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    // Trigger WM_NCCALCSIZE before WebView2 creation so initial client bounds match the full square.
    SetWindowPos(window_, nullptr, 0, 0, 0, 0,
        SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    initialize_webview();

    MSG message{};
    while (true) {
        HANDLE thread = splash_ ? splash_->thread_handle() : nullptr;
        const auto result = MsgWaitForMultipleObjectsEx(thread ? 1 : 0, thread ? &thread : nullptr, INFINITE,
                                                        QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (result == WAIT_FAILED) return 12;
        if (thread && result == WAIT_OBJECT_0) {
            // A failed renderer can exit before its posted notification is dispatched.
            if (!startup_complete_) finish_startup(false);
            splash_.reset();
            if (closing_) DestroyWindow(window_);
            continue;
        }
        if (!PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) continue;
        if (message.message == WM_QUIT) return static_cast<int>(message.wParam);
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

LRESULT CALLBACK AppWindow::window_proc(
    HWND window,
    UINT message,
    WPARAM w_parameter,
    LPARAM l_parameter) {
    AppWindow* application = nullptr;
    if (message == WM_NCCREATE) {
        const auto* create =
            reinterpret_cast<const CREATESTRUCTW*>(l_parameter);
        application =
            static_cast<AppWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(
            window,
            GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(application));
        application->window_ = window;
    } else {
        application = reinterpret_cast<AppWindow*>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
    }

    if (application != nullptr) {
        return application->handle_message(
            message,
            w_parameter,
            l_parameter);
    }
    return DefWindowProcW(window, message, w_parameter, l_parameter);
}

LRESULT AppWindow::handle_message(
    const UINT message,
    const WPARAM w_parameter,
    const LPARAM l_parameter) {
    switch (message) {
        case WM_NCCALCSIZE:
            // Keep the resizable system window and its taskbar behavior, but own the full client area.
            if (native_status_.empty()) return 0;
            break;
        case WM_SYSCOMMAND:
            if ((w_parameter & 0xfff0) == SC_MAXIMIZE) return 0;
            break;
        case WM_MOVE:
            if (splash_ && !startup_complete_) {
                RECT bounds{};
                GetWindowRect(window_, &bounds);
                SetWindowPos(splash_->popup(), nullptr, bounds.left, bounds.top, 0, 0,
                             SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            if (webview_controller_) webview_controller_->NotifyParentWindowPositionChanged();
            break;
        case WM_SIZE:
            if (splash_ && !startup_complete_ && (w_parameter == SIZE_MINIMIZED ||
                LOWORD(l_parameter) != splash_->side() || HIWORD(l_parameter) != splash_->side())) {
                finish_startup(false);
            }
            resize_webview();
            return 0;
        case WM_GETMINMAXINFO: {
            auto* information =
                reinterpret_cast<MINMAXINFO*>(l_parameter);
            const auto dpi = GetDpiForWindow(window_);
            const auto minimum =
                scale_for_dpi(minimum_window_size, dpi);
            const auto maximum =
                scale_for_dpi(maximum_window_size, dpi);
            information->ptMinTrackSize = {minimum, minimum};
            information->ptMaxTrackSize = {maximum, maximum};
            return 0;
        }
        case WM_SIZING:
            enforce_square_resize(
                w_parameter,
                *reinterpret_cast<RECT*>(l_parameter));
            return TRUE;
        case WM_DPICHANGED: {
            if (splash_) finish_startup(false);
            const auto* suggested =
                reinterpret_cast<const RECT*>(l_parameter);
            const auto width = suggested->right - suggested->left;
            const auto height = suggested->bottom - suggested->top;
            const auto size = std::max(width, height);
            SetWindowPos(
                window_,
                nullptr,
                suggested->left,
                suggested->top,
                size,
                size,
                SWP_NOACTIVATE | SWP_NOZORDER);
            return 0;
        }
        case StartupSplash::message: {
            if (!splash_ || startup_complete_) return 0;
            using Signal = StartupSplash::Signal;
            switch (static_cast<Signal>(w_parameter)) {
                case Signal::primed:
                    if (SetWindowPos(splash_->popup(), nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE |
                                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW)) {
                        splash_->begin();
                    } else {
                        finish_startup(false);
                    }
                    break;
                case Signal::opaque:
                    plate_opaque_ = true;
                    try_prepare_window();
                    break;
                case Signal::settled:
                    dial_settled_ = true;
                    finish_startup(true);
                    break;
                case Signal::failed:
                    finish_startup(false);
                    break;
            }
            return 0;
        }
        case WM_TIMER:
            if (w_parameter == paint_timeout_timer) {
                window_painted(true);
                return 0;
            }
            if (w_parameter == target_monitor_timer && target_process_.valid() &&
                WaitForSingleObject(target_process_.get(), 0) == WAIT_OBJECT_0) {
                const bool had_slots = std::any_of(savestate_view_.slots.begin(), savestate_view_.slots.end(),
                    [](const SnapshotEngine::SlotInfo& slot) { return slot.occupied; });
                end_session(false);
                state_ = "exited";
                status_.error = ErrorCode::target_exited;
                if (had_slots) savestate_view_.notice = "目标进程已退出，内存存档槽已失效。";
                post_status();
            }
            return 0;
        case worker_update:
            deliver_updates();
            return 0;
        case pick_launch_executable:
            launch_software({});
            return 0;
        case shortcut_action_message:
            handle_shortcut(w_parameter);
            return 0;
        case shortcut_recorded_message: {
            const auto combo = ShortcutManager::recorded_combo(w_parameter, l_parameter);
            post({{"type", "shortcutRecorded"}, {"combo", combo ? Json(*combo) : Json(nullptr)}});
            return 0;
        }
        case WM_PAINT:
            paint_native_status();
            return 0;
        case WM_CLOSE:
            if (splash_) {
                closing_ = true;
                finish_startup(false);
                return 0;
            }
            break;
        case WM_DESTROY:
            save_placement();
            {
                std::lock_guard lock(updates_mutex_);
                scan_cancel_.request_stop();
            }
            scanner_.request_stop();
            if (scanner_.joinable()) scanner_.join();
            if (savestate_view_.commit_failed) client_.terminate_target();
            end_session(!savestate_view_.commit_failed);
            if (launcher_.joinable()) launcher_.join();
            {
                std::lock_guard lock(updates_mutex_);
                if (launch_result_) {
                    terminate_suspended_process(
                        launch_result_->process ? launch_result_->process->pid : 0,
                        launch_result_->main_thread);
                    launch_result_.reset();
                }
            }
            if (webview_controller_) webview_controller_->Close();
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window_, message, w_parameter, l_parameter);
}

void AppWindow::show_window() {
    window_shown_ = true;
    if (webview_controller_ && native_status_.empty()) {
        webview_controller_->put_IsVisible(TRUE);
        resize_webview();
    }
    ShowWindow(window_, show_command_);
    UpdateWindow(window_);
    if (splash_) splash_->window_shown();
}

void AppWindow::try_prepare_window() {
    if (!plate_opaque_ || !web_ready_ || window_shown_ || startup_complete_) return;
    const BOOL disabled = TRUE;
    DwmSetWindowAttribute(window_, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled));
    show_window();
    if (startup_complete_) return; // ShowWindow can synchronously change the size or DPI.
    post({{"type", "prepareWindow"}});
    if (!SetTimer(window_, paint_timeout_timer, 500, nullptr)) window_painted(true);
}

void AppWindow::window_painted(bool timeout) {
    if (!window_shown_ || web_painted_ || startup_complete_ || !splash_) return;
    KillTimer(window_, paint_timeout_timer);
    web_painted_ = true;
    splash_->web_painted(timeout);
    finish_startup(true);
}

void AppWindow::finish_startup(bool animate) {
    if (startup_complete_ || (animate && !(window_shown_ && web_painted_ && dial_settled_))) return;
    startup_complete_ = true;
    KillTimer(window_, paint_timeout_timer);
    if (!closing_ && !window_shown_) show_window();
    if (web_ready_ && document_uri_ != start_document) {
        post({{"type", "revealWindow"}, {"animate", animate}});
    }
    if (splash_) {
        ShowWindow(splash_->popup(), SW_HIDE);
        const BOOL disabled = FALSE;
        DwmSetWindowAttribute(window_, DWMWA_TRANSITIONS_FORCEDISABLED, &disabled, sizeof(disabled));
        splash_->stop();
    }
}

void AppWindow::initialize_webview() {
    if (const auto exe = executable_path()) ui_directory_ = exe->parent_path() / L"resources" / L"ui";
    std::error_code error;
    if (!ui_directory_ || !std::filesystem::is_regular_file(*ui_directory_ / L"index.html", error)) {
        fail_webview(
            L"界面资源缺失。请先在 ui 目录执行 npm run build，"
            L"再重新构建 Controller。");
        return;
    }
    const auto user_data = user_data_directory();
    if (!user_data.has_value()) {
        fail_webview(L"无法创建 WebView2 用户数据目录。");
        return;
    }

    if (!elevated_target_ && (show_command_ == SW_SHOWNORMAL || show_command_ == SW_SHOW ||
                              show_command_ == SW_SHOWNOACTIVATE || show_command_ == SW_SHOWDEFAULT)) {
        splash_ = StartupSplash::create(window_);
    }
    document_uri_ = start_document;
    if (splash_) document_uri_ += L"?splash=1";

    const auto result = CreateCoreWebView2EnvironmentWithOptions(
        nullptr,
        user_data->c_str(),
        nullptr,
        Callback<
            ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [this](
                const HRESULT status,
                ICoreWebView2Environment* environment) -> HRESULT {
                if (FAILED(status) || environment == nullptr) {
                    fail_webview_runtime(
                        L"WebView2 初始化失败。请安装或修复 "
                        L"Microsoft Edge WebView2 Runtime。");
                    return S_OK;
                }
                return environment->CreateCoreWebView2Controller(
                    window_,
                    Callback<
                        ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [this](
                            const HRESULT controller_status,
                            ICoreWebView2Controller* controller)
                            -> HRESULT {
                            if (FAILED(controller_status) ||
                                controller == nullptr) {
                                fail_webview(
                                    L"WebView2 窗口创建失败。");
                                return S_OK;
                            }
                            webview_controller_ = controller;
                            if (FAILED(controller->get_CoreWebView2(
                                    &webview_)) ||
                                webview_ == nullptr) {
                                fail_webview(
                                    L"WebView2 核心接口不可用。");
                                return S_OK;
                            }
                            configure_webview();
                            return S_OK;
                        })
                        .Get());
            })
            .Get());
    if (FAILED(result)) {
        fail_webview_runtime(
            L"WebView2 Runtime 不可用。请安装后重试。");
    }
}

void AppWindow::configure_webview() {
    resize_webview();
    // Hidden parent windows make WebView2 start with IsVisible=FALSE; keep it enabled so it renders before ShowWindow.
    if (native_status_.empty()) webview_controller_->put_IsVisible(TRUE);
    ComPtr<ICoreWebView2Controller2> controller2;
    if (SUCCEEDED(webview_controller_.As(&controller2)))
        controller2->put_DefaultBackgroundColor({255, 3, 2, 1});

    ComPtr<ICoreWebView2Settings> settings;
    if (FAILED(webview_->get_Settings(&settings)) ||
        settings == nullptr ||
        FAILED(settings->put_IsScriptEnabled(TRUE)) ||
        FAILED(settings->put_IsWebMessageEnabled(TRUE)) ||
        FAILED(settings->put_AreDefaultScriptDialogsEnabled(FALSE)) ||
        FAILED(settings->put_IsStatusBarEnabled(FALSE)) ||
        FAILED(settings->put_AreDevToolsEnabled(FALSE)) ||
        FAILED(settings->put_AreDefaultContextMenusEnabled(FALSE)) ||
        FAILED(settings->put_AreHostObjectsAllowed(FALSE)) ||
        FAILED(settings->put_IsZoomControlEnabled(FALSE))) {
        fail_webview(L"无法应用 WebView2 安全设置。");
        return;
    }

    ComPtr<ICoreWebView2Settings9> settings9;
    if (SUCCEEDED(settings.As(&settings9))) settings9->put_IsNonClientRegionSupportEnabled(TRUE);

    ComPtr<ICoreWebView2_3> webview3;
    if (FAILED(webview_.As(&webview3)) ||
        FAILED(webview3->SetVirtualHostNameToFolderMapping(
            virtual_host,
            ui_directory_->c_str(),
            COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY_CORS))) {
        fail_webview(L"无法映射本地受信界面资源。");
        return;
    }

    if (!register_webview_handlers()) {
        fail_webview(L"无法建立受信的 WebView2 消息边界。");
        return;
    }

    if (FAILED(webview_->Navigate(document_uri_.c_str()))) {
        fail_webview(L"无法打开本地界面。");
    }
}

bool AppWindow::register_webview_handlers() {
    EventRegistrationToken token{};
    const auto navigation_result = webview_->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [this](
                ICoreWebView2*,
                ICoreWebView2NavigationStartingEventArgs* args)
                -> HRESULT {
                LPWSTR raw_uri = nullptr;
                if (FAILED(args->get_Uri(&raw_uri)) ||
                    raw_uri == nullptr) {
                    args->put_Cancel(TRUE);
                    return S_OK;
                }
                const CoTaskMemString uri{raw_uri};
                if (std::wstring_view{uri.get()} != document_uri_) {
                    args->put_Cancel(TRUE);
                }
                return S_OK;
            })
            .Get(),
        &token);

    const auto navigation_completed_result =
        webview_->add_NavigationCompleted(
            Callback<ICoreWebView2NavigationCompletedEventHandler>(
                [this](
                    ICoreWebView2*,
                    ICoreWebView2NavigationCompletedEventArgs* args)
                    -> HRESULT {
                    BOOL succeeded = FALSE;
                    if (FAILED(args->get_IsSuccess(&succeeded)) ||
                        succeeded == FALSE) {
                        fail_webview(
                            L"本地界面加载失败。资源可能不完整。");
                    }
                    return S_OK;
                })
                .Get(),
            &token);

    const auto message_result = webview_->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [this](
                ICoreWebView2*,
                ICoreWebView2WebMessageReceivedEventArgs* args)
                -> HRESULT {
                handle_web_message(args);
                return S_OK;
            })
            .Get(),
        &token);

    const auto permission_result = webview_->add_PermissionRequested(
        Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](
                ICoreWebView2*,
                ICoreWebView2PermissionRequestedEventArgs* args)
                -> HRESULT {
                return args->put_State(
                    COREWEBVIEW2_PERMISSION_STATE_DENY);
            })
            .Get(),
        &token);

    const auto new_window_result = webview_->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](
                ICoreWebView2*,
                ICoreWebView2NewWindowRequestedEventArgs* args)
                -> HRESULT {
                return args->put_Handled(TRUE);
            })
            .Get(),
        &token);

    const auto process_failed_result = webview_->add_ProcessFailed(
        Callback<ICoreWebView2ProcessFailedEventHandler>(
            [this](
                ICoreWebView2*,
                ICoreWebView2ProcessFailedEventArgs*) -> HRESULT {
                fail_webview(
                    L"WebView2 渲染进程失效。当前状态已标记为未知。");
                return S_OK;
            })
            .Get(),
        &token);

    return SUCCEEDED(navigation_result) &&
           SUCCEEDED(navigation_completed_result) &&
           SUCCEEDED(message_result) &&
           SUCCEEDED(permission_result) &&
           SUCCEEDED(new_window_result) &&
           SUCCEEDED(process_failed_result);
}
void AppWindow::fail_webview(const std::wstring_view message) {
    if (savestate_view_.commit_failed) client_.terminate_target();
    end_session(!savestate_view_.commit_failed);
    native_status_.assign(message);
    finish_startup(false);
    if (webview_controller_ != nullptr) {
        webview_controller_->put_IsVisible(FALSE);
    }
    if (window_ != nullptr) {
        SetWindowPos(window_, nullptr, 0, 0, 0, 0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
        InvalidateRect(window_, nullptr, TRUE);
    }
}

void AppWindow::fail_webview_runtime(
    const std::wstring_view message) {
    fail_webview(message);
    if (window_ == nullptr ||
        MessageBoxW(
            window_,
            L"TimeTransle 需要 Microsoft Edge WebView2 Runtime。"
            L"\n\n是否打开 Microsoft 官方下载页面？",
            L"TimeTransle · WebView2 Runtime",
            MB_YESNO | MB_ICONERROR | MB_DEFBUTTON1) != IDYES) {
        return;
    }
    const auto launch_result = ShellExecuteW(
        window_,
        L"open",
        webview2_download_page,
        nullptr,
        nullptr,
        SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(launch_result) <= 32) {
        native_status_ =
            L"无法打开 WebView2 官方下载页面，请检查默认浏览器设置。";
        InvalidateRect(window_, nullptr, TRUE);
    }
}

void AppWindow::resize_webview() const {
    if (webview_controller_ == nullptr || window_ == nullptr) {
        return;
    }
    RECT bounds{};
    if (GetClientRect(window_, &bounds) != FALSE) {
        webview_controller_->put_Bounds(bounds);
    }
}

void AppWindow::paint_native_status() const {
    PAINTSTRUCT paint{};
    const auto device = BeginPaint(window_, &paint);
    if (!device) return;
    RECT bounds{};
    GetClientRect(window_, &bounds);
    SetDCBrushColor(device, RGB(3, 2, 1));
    FillRect(device, &bounds, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    if (!native_status_.empty()) {
        SetBkMode(device, TRANSPARENT);
        SetTextColor(device, RGB(238, 208, 162));
        InflateRect(&bounds, -16, -16);
        DrawTextW(device, native_status_.c_str(), -1, &bounds, DT_CENTER | DT_WORDBREAK);
    }
    EndPaint(window_, &paint);
}

void AppWindow::post(const Json& message) {
    if (!webview_) return;
    const auto ascii = message.dump(-1, ' ', true);
    webview_->PostWebMessageAsJson(std::wstring(ascii.begin(), ascii.end()).c_str());
}

void AppWindow::post_settings() {
    post({{"type", "settings"}, {"settings", settings_to_json(settings_)}});
}

void AppWindow::post_status() {
    Json slots = Json::array();
    for (std::size_t i = 0; i < savestate_view_.slots.size(); ++i) {
        const auto& slot = savestate_view_.slots[i];
        slots.push_back({{"index", i}, {"occupied", slot.occupied}, {"sizeMb", slot.size_mb},
                         {"lastMs", slot.last_ms}, {"savedAt", slot.saved_at}});
    }
    const auto runtime = status_.runtime == TargetRuntime::unity_mono ? "unityMono" :
                         status_.runtime == TargetRuntime::unity_il2cpp ? "unityIl2Cpp" : "generic";
    post({{"type", "status"}, {"state", state_}, {"target", target_ ? process_json(*target_) : Json(nullptr)},
          {"speed", status_.speed}, {"paused", status_.paused != 0},
          {"sleepScaling", state_ == "attached" ? status_.sleep_scaling != 0 : settings_.sleep_scaling},
          {"runtime", runtime}, {"effect", effect_name(status_.effect)},
          {"savestateEnabled", status_.savestate_enabled != 0}, {"savestateReady", status_.savestate_ready != 0},
          {"savestateBusy", savestate_view_.busy}, {"activeSlot", active_slot_}, {"slots", std::move(slots)},
          {"savestateHealthFlags", status_.health_flags | savestate_view_.health_flags},
          {"savestateCommitFailed", savestate_view_.commit_failed},
          {"savestateNotice", savestate_view_.notice.empty() ? Json(nullptr) : Json(savestate_view_.notice)},
          {"savestateError", savestate_view_.error == ErrorCode::ok ? Json(nullptr) : Json(to_string(savestate_view_.error))},
          {"savestateErrorDetail", savestate_view_.error_detail.empty() ? Json(nullptr) : Json(savestate_view_.error_detail)},
          {"error", status_.error == ErrorCode::ok ? Json(nullptr) : Json(to_string(status_.error))}});
}

void AppWindow::handle_web_message(ICoreWebView2WebMessageReceivedEventArgs* args) {
    LPWSTR raw{};
    if (FAILED(args->get_Source(&raw))) return;
    CoTaskMemString source(raw);
    if (!source || std::wstring_view(source.get()) != document_uri_) return;
    if (FAILED(args->get_WebMessageAsJson(&raw))) return;
    CoTaskMemString body(raw);
    if (!body) return;
    const auto message = Json::parse(utf8(body.get()), nullptr, false);
    if (!message.is_object()) return;
    try {
        dispatch(message);
    } catch (const Json::exception&) {
        log_line("controller", "Invalid UI message");
    }
}

void AppWindow::dispatch(const Json& message) {
    const auto type = message.at("type").get<std::string>();
    if (type == "init") {
        post_settings();
        post_status();
        if (auto target = std::exchange(elevated_target_, std::nullopt)) attach(*target);
    } else if (type == "windowReady") {
        web_ready_ = true;
        if (startup_complete_) {
            // The GPU may have failed before the covered document subscribed.
            if (document_uri_ != start_document) post({{"type", "revealWindow"}, {"animate", false}});
            return;
        }
        if (splash_) splash_->window_ready();
        if (!splash_ || message.value("plain", false)) finish_startup(false);
        else try_prepare_window();
    } else if (type == "windowPainted") {
        window_painted(false);
    } else if (type == "minimizeWindow") {
        PostMessageW(window_, WM_SYSCOMMAND, SC_MINIMIZE, 0);
    } else if (type == "closeWindow") {
        PostMessageW(window_, WM_CLOSE, 0, 0);
    } else if (type == "startResize") {
        const int edge = message.at("edge").get<int>();
        if (edge >= WMSZ_LEFT && edge <= WMSZ_BOTTOMRIGHT) {
            // Leave the WebView callback before entering Windows' modal sizing loop.
            ReleaseCapture();
            PostMessageW(window_, WM_NCLBUTTONDOWN, static_cast<WPARAM>(HTLEFT + edge - 1),
                         static_cast<LPARAM>(GetMessagePos()));
        }
    } else if (type == "listProcesses") {
        request_scan();
    } else if (type == "launchSoftware") {
        auto path = message.value("path", std::string{});
        // Show the modal dialog after the WebView2 callback returns.
        if (path.empty()) PostMessageW(window_, pick_launch_executable, 0, 0);
        else launch_software(std::move(path));
    } else if (type == "selectSlot" || type == "saveState" || type == "loadState" || type == "clearSlot") {
        const auto& slot = message.at("slot");
        if (slot.is_number_unsigned()) handle_slot(type, slot.get<std::size_t>());
    } else if (type == "attach") {
        const auto& text = message.at("creationTime").get_ref<const std::string&>();
        std::uint64_t creation{};
        auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), creation);
        const auto pid = message.at("pid").get<std::uint32_t>();
        if (error == std::errc{} && end == text.data() + text.size() && creation && pid)
            attach({pid, creation});
    } else if (type == "detach") {
        end_session(true);
        target_.reset();
        state_ = "idle";
        post_status();
    } else if (type == "terminateTarget") {
        const bool had_slots = std::any_of(savestate_view_.slots.begin(), savestate_view_.slots.end(),
            [](const SnapshotEngine::SlotInfo& slot) { return slot.occupied; });
        client_.terminate_target();
        end_session(false);
        state_ = "exited";
        status_.error = ErrorCode::target_exited;
        if (had_slots) savestate_view_.notice = "目标进程已退出，内存存档槽已失效。";
        post_status();
    } else if (type == "setSpeed") {
        client_.submit({.op = CommandOp::set_speed,
            .value = std::clamp(message.at("speed").get<double>(), minimum_speed, maximum_speed)});
    } else if (type == "setPaused") {
        client_.submit({.op = CommandOp::set_paused, .flag = message.at("paused").get<bool>() ? 1U : 0U});
    } else if (type == "step") {
        client_.submit({.op = CommandOp::step_ms, .value = settings_.step_ms});
    } else if (type == "reset") {
        client_.submit({.op = CommandOp::reset});
    } else if (type == "updateSettings") {
        auto updated = settings_;
        apply_ui_settings(updated, message.at("settings"));
        const bool sleep_changed = updated.sleep_scaling != settings_.sleep_scaling;
        settings_ = std::move(updated);
        if (!store_.save(settings_)) log_line("controller", "Cannot save settings");
        shortcuts_.set_bindings(settings_.shortcuts);
        if (sleep_changed && state_ == "attached")
            client_.submit({.op = CommandOp::set_sleep_scaling, .flag = settings_.sleep_scaling ? 1U : 0U});
        post_settings();
    } else if (type == "setShortcutRecording") {
        shortcuts_.set_recording(message.at("recording").get<bool>());
    } else if (type == "relaunchElevated") {
        relaunch_elevated();
    } else if (type == "openLogs") {
        if (auto dir = log_directory())
            ShellExecuteW(window_, L"open", dir->c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void AppWindow::save_placement() {
    RECT rect{};
    if (IsIconic(window_) || IsZoomed(window_) || !GetWindowRect(window_, &rect)) return;
    const int size = MulDiv(rect.right - rect.left, 96, static_cast<int>(GetDpiForWindow(window_)));
    settings_.window = {true, rect.left, rect.top, std::clamp(size, minimum_window_size, maximum_window_size)};
    if (!store_.save(settings_)) log_line("controller", "Cannot save window placement");
}

void AppWindow::handle_shortcut(size_t action) {
    if (action >= std::size(binding_fields)) return;
    const auto field = binding_fields[action];
    if (field.member == &ShortcutBindings::saveState || field.member == &ShortcutBindings::loadState) {
        handle_slot(field.name, active_slot_);
    } else if (field.member != &ShortcutBindings::toggleWindow) {
        post({{"type", "shortcutAction"}, {"action", field.name}});
    } else if (IsWindowVisible(window_) && !IsIconic(window_)) {
        ShowWindow(window_, SW_HIDE);
    } else {
        ShowWindow(window_, SW_RESTORE);
        SetForegroundWindow(window_);
        if (webview_controller_)
            webview_controller_->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
}

void AppWindow::handle_slot(std::string_view action, std::size_t slot) {
    const bool recovery_load = action == "loadState" && savestate_view_.commit_failed;
    const bool occupied = slot < SnapshotEngine::slot_count && savestate_view_.slots[slot].occupied;
    const auto reject = [&](bool enqueue_failed) {
        log_line("savestate", std::format("rejected action={} slot={} enabled={} ready={} busy={} occupied={} "
                                         "commit_failed={} enqueue_failed={}",
                 action, slot + 1, status_.savestate_enabled, status_.savestate_ready, savestate_view_.busy,
                 occupied, savestate_view_.commit_failed, enqueue_failed));
    };
    if (slot >= SnapshotEngine::slot_count || (!status_.savestate_enabled && !recovery_load)) return reject(false);
    if (action == "selectSlot") {
        active_slot_ = slot;
        post_status();
        return;
    }
    if (savestate_view_.busy || (!status_.savestate_ready && !recovery_load) ||
        (action != "saveState" && !occupied) || (action == "saveState" && savestate_view_.commit_failed))
        return reject(false);
    const bool queued = action == "saveState" ? client_.save_slot(slot) :
                        action == "loadState" ? client_.load_slot(slot) : client_.clear_slot(slot);
    if (!queued) return reject(true);
    savestate_view_.busy = true;
    post_status();
}

void AppWindow::launch_software(std::string path) {
    if (launcher_.joinable()) return;
    if (path.empty()) {
        std::wstring selected(32768, L'\0');
        OPENFILENAMEW dialog{.lStructSize = sizeof(OPENFILENAMEW)};
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = L"可执行程序 (*.exe)\0*.exe\0";
        dialog.lpstrFile = selected.data();
        dialog.nMaxFile = static_cast<DWORD>(selected.size());
        dialog.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&dialog)) return;
        path = utf8(selected.c_str());
    }
    end_session(true);
    target_.reset();
    settings_.last_launch_path = path;
    if (!store_.save(settings_)) log_line("controller", "Cannot save launch path");
    post_settings();
    state_ = "attaching";
    post_status();
    launcher_ = std::jthread([this, path = std::move(path)](std::stop_token stop) {
        const auto exe = executable_path();
        auto result = exe ? launch_with_software_renderer(std::u8string(path.begin(), path.end()), exe->parent_path(), stop)
                          : LaunchResult{.error = ErrorCode::launch_failed};
        std::lock_guard lock(updates_mutex_);
        launch_result_ = std::move(result);
        PostMessageW(window_, worker_update, 0, 0);
    });
}

void AppWindow::end_session(bool graceful) {
    launcher_.request_stop();
    KillTimer(window_, target_monitor_timer);
    client_.stop(graceful);
    target_process_.reset();
    std::lock_guard lock(updates_mutex_);
    latest_status_.reset();
    latest_savestate_.reset();
    savestate_view_ = {};
    active_slot_ = 0;
    status_ = {};
}

void AppWindow::attach(TargetIdentity identity, LaunchContext launch_context) {
    end_session(true);
    enable_savestate_ = identity.enable_savestate;
    target_process_.reset(OpenProcess(SYNCHRONIZE, FALSE, identity.pid));
    target_ = query_process(identity.pid);
    if (!target_ || target_->creation_time != identity.creation_time) {
        target_.reset();
        terminate_suspended_process(identity.pid, launch_context.main_thread);
        apply_status({.error = ErrorCode::target_exited});
        return;
    }
    // query_process provides identity and image data. Window titles belong to the catalog.
    EnumWindows([](HWND hwnd, LPARAM data) -> BOOL {
        auto& process = *reinterpret_cast<ProcessInfo*>(data);
        DWORD pid{};
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid != process.pid || !IsWindowVisible(hwnd)) return TRUE;
        wchar_t title[512]{};
        if (!GetWindowTextW(hwnd, title, static_cast<int>(std::size(title)))) return TRUE;
        process.window_title = title;
        process.has_window = true;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&*target_));
    const auto exe = executable_path();
    if (!exe) {
        terminate_suspended_process(identity.pid, launch_context.main_thread);
        apply_status({.error = ErrorCode::internal_error});
        return;
    }
    state_ = "attaching";
    post_status();
    if (target_process_.valid()) SetTimer(window_, target_monitor_timer, target_monitor_period_ms, nullptr);
    client_.start(*target_, exe->parent_path(), settings_.sleep_scaling, enable_savestate_, [this](StatusPacket packet) {
        std::lock_guard lock(updates_mutex_);
        latest_status_ = packet;
        PostMessageW(window_, worker_update, 0, 0);
    }, [this](SavestateSnapshotView view) {
        std::lock_guard lock(updates_mutex_);
        latest_savestate_ = std::move(view);
        PostMessageW(window_, worker_update, 0, 0);
    }, std::move(launch_context));
}

void AppWindow::apply_status(StatusPacket packet) {
    if (packet.error == ErrorCode::ok) {
        state_ = "attached";
    } else {
        const bool had_slots = std::any_of(savestate_view_.slots.begin(), savestate_view_.slots.end(),
            [](const SnapshotEngine::SlotInfo& slot) { return slot.occupied; });
        if (target_process_.valid() && WaitForSingleObject(target_process_.get(), 0) == WAIT_OBJECT_0)
            packet.error = ErrorCode::target_exited;
        end_session(false);
        if (packet.error == ErrorCode::target_exited && had_slots)
            savestate_view_.notice = "目标进程已退出，内存存档槽已失效。";
        switch (packet.error) {
            case ErrorCode::elevation_required: state_ = "elevationRequired"; break;
            case ErrorCode::target_exited: state_ = "exited"; break;
            default: state_ = "error"; break;
        }
    }
    status_ = packet;
    post_status();
}

void AppWindow::relaunch_elevated() {
    if (state_ != "elevationRequired" || !target_) return;
    const auto exe = executable_path();
    if (!exe) return;
    const auto args = std::wstring(enable_savestate_ ? L"--elevated-savestate " : L"--elevated-target ") +
                      std::to_wstring(target_->pid) + L" " +
                      std::to_wstring(target_->creation_time);
    SHELLEXECUTEINFOW launch{.cbSize = sizeof(SHELLEXECUTEINFOW)};
    launch.hwnd = window_;
    launch.lpVerb = L"runas";
    launch.lpFile = exe->c_str();
    launch.lpParameters = args.c_str();
    launch.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&launch)) PostMessageW(window_, WM_CLOSE, 0, 0);
    else if (GetLastError() == ERROR_CANCELLED) post({{"type", "elevationCancelled"}});
    else apply_status({.error = ErrorCode::access_denied});
}

void AppWindow::request_scan() {
    std::lock_guard lock(updates_mutex_);
    scan_cancel_.request_stop();
    scan_cancel_ = {};
    scan_updates_.clear();
    scan_requested_ = true;
    scan_changed_.notify_one();
}

void AppWindow::scan_loop(std::stop_token stop) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    for (;;) {
        std::unique_lock lock(updates_mutex_);
        scan_changed_.wait(lock, stop, [this] { return scan_requested_; });
        if (stop.stop_requested()) break;
        scan_requested_ = false;
        const auto scan = scan_cancel_.get_token();
        lock.unlock();
        scan_processes(scan);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

void AppWindow::scan_processes(std::stop_token scan) {
    const auto processes = enumerate_processes();
    Json list = Json::array();
    std::vector<const ProcessInfo*> missing;
    for (const auto& process : processes) {
        if (scan.stop_requested()) return;
        auto item = process_json(process);
        auto icon = cached_process_icon(process.path);
        item["icon"] = icon.value_or("");
        item["hasWindow"] = process.has_window;
        list.push_back(std::move(item));
        if (!icon) missing.push_back(&process);
    }
    enqueue_scan(scan, {{"type", "processList"}, {"processes", std::move(list)}});
    Json icons = Json::object();
    for (const auto* process : missing) {
        if (scan.stop_requested()) return;
        auto icon = extract_process_icon_data_url(process->path);
        if (!icon.empty()) icons[std::to_string(process->pid)] = std::move(icon);
        if (icons.size() == 8 || (process == missing.back() && !icons.empty())) {
            enqueue_scan(scan, {{"type", "processIcons"}, {"icons", std::move(icons)}});
            icons = Json::object();
        }
    }
}

void AppWindow::enqueue_scan(std::stop_token scan, Json message) {
    std::lock_guard lock(updates_mutex_);
    if (scan.stop_requested()) return;
    scan_updates_.push_back(std::move(message));
    PostMessageW(window_, worker_update, 0, 0);
}

void AppWindow::deliver_updates() {
    std::deque<Json> messages;
    std::optional<StatusPacket> packet;
    std::optional<SavestateSnapshotView> view;
    std::optional<LaunchResult> launch;
    {
        std::lock_guard lock(updates_mutex_);
        messages.swap(scan_updates_);
        packet = std::exchange(latest_status_, std::nullopt);
        view = std::exchange(latest_savestate_, std::nullopt);
        launch = std::exchange(launch_result_, std::nullopt);
    }
    if (view) savestate_view_ = std::move(*view);
    if (packet) apply_status(*packet);
    else if (view) post_status();
    if (launch) {
        const bool cancelled = launcher_.get_stop_token().stop_requested();
        launcher_.join();
        if (cancelled) {
            terminate_suspended_process(launch->process ? launch->process->pid : 0, launch->main_thread);
        } else if (launch->process) {
            const TargetIdentity identity{launch->process->pid, launch->process->creation_time, true};
            LaunchContext context{std::move(launch->main_thread), launch->main_tid,
                                  std::move(launch->audio_pipe_name)};
            attach(identity, std::move(context));
        } else {
            terminate_suspended_process(0, launch->main_thread);
            apply_status({.error = launch->error});
        }
    }
    for (const auto& message : messages) post(message);
}
} // namespace timetransle::controller
