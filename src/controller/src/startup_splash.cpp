#include "startup_splash.hpp"
#include "dial_spec.hpp"
#include "timetransle/shared/log.hpp"
#include <d3d11.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <dcomp.h>
#include <dwmapi.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <numbers>
#include <vector>

namespace timetransle::controller {
namespace {
using Microsoft::WRL::ComPtr;
using Json = nlohmann::json;
constexpr float pi = std::numbers::pi_v<float>;
constexpr float assembly_ms = 1240.f;
constexpr float reveal_ms = 180.f;
constexpr wchar_t popup_class[] = L"TimeTransle.StartupSplash";

void check(HRESULT result) {
    if (FAILED(result)) throw result;
}

LONGLONG qpc() {
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

double milliseconds(LONGLONG ticks) {
    static const double factor = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return 1000.0 / static_cast<double>(frequency.QuadPart);
    }();
    return static_cast<double>(ticks) * factor;
}
} // namespace

// Only the renderer writes frame data. The UI reads it once after thread exit.
struct SplashTrace {
    struct Frame { LONGLONG renderStart, presentStart, presentEnd; };
    std::vector<Frame> frames;
    std::string adapter;
    DWORD refresh_hz{};
    LONGLONG origin{qpc()};
    LONGLONG primed{}, plate_opaque{}, window_ready{}, window_shown{}, window_painted{}, dial_settled{}, handoff{};
    bool paint_timeout{};

    void display(IDXGIDevice* device, HMONITOR monitor) {
        ComPtr<IDXGIAdapter> gpu;
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(device->GetAdapter(&gpu)) && SUCCEEDED(gpu->GetDesc(&desc))) {
            char name[512]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
            adapter = name;
        }
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        if (GetMonitorInfoW(monitor, &info) && EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
            refresh_hz = mode.dmDisplayFrequency;
    }

    void report(UINT dpi, int side) const {
        std::vector<double> intervals;
        double draw = 0;
        for (size_t i = 0; i < frames.size(); ++i) {
            draw += milliseconds(frames[i].presentStart - frames[i].renderStart);
            if (i) intervals.push_back(milliseconds(frames[i].presentEnd - frames[i - 1].presentEnd));
        }
        std::sort(intervals.begin(), intervals.end());
        const auto count = static_cast<double>(frames.size());
        const double span = frames.empty() ? 0 : milliseconds(frames.back().presentEnd - frames.front().presentEnd);
        const auto elapsed = [this](LONGLONG stamp) { return stamp ? milliseconds(stamp - origin) : -1.0; };
        log_line("splash", std::format(
            "adapter=\"{}\" dpi={} window={}x{} refresh_hz={} submitted_frames={} submit_fps={:.1f} "
            "p95_submit_ms={:.2f} max_submit_ms={:.2f} avg_draw_ms={:.2f} primed_ms={:.2f} "
            "plate_opaque_ms={:.2f} window_ready_ms={:.2f} window_shown_ms={:.2f} window_painted_ms={:.2f} "
            "dial_settled_ms={:.2f} handoff_ms={:.2f} paint_timeout={}",
            adapter, dpi, side, side, refresh_hz, frames.size(), span > 0 ? (count - 1) * 1000 / span : 0,
            intervals.empty() ? 0 : intervals[(intervals.size() * 95 - 1) / 100],
            intervals.empty() ? 0 : intervals.back(), frames.empty() ? 0 : draw / count,
            elapsed(primed), elapsed(plate_opaque), elapsed(window_ready), elapsed(window_shown),
            elapsed(window_painted), elapsed(dial_settled), elapsed(handoff), paint_timeout));
    }
};

namespace {
ComPtr<IDXGIAdapter1> monitor_adapter(IDXGIFactory2* factory, HMONITOR monitor) {
    for (UINT i = 0; ; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        const auto result = factory->EnumAdapters1(i, &adapter);
        if (result == DXGI_ERROR_NOT_FOUND) return {};
        check(result);
        DXGI_ADAPTER_DESC1 desc{};
        check(adapter->GetDesc1(&desc));
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        for (UINT j = 0; ; ++j) {
            ComPtr<IDXGIOutput> output;
            const auto next = adapter->EnumOutputs(j, &output);
            if (next == DXGI_ERROR_NOT_FOUND) break;
            check(next);
            DXGI_OUTPUT_DESC display{};
            check(output->GetDesc(&display));
            if (display.Monitor == monitor) return adapter;
        }
    }
}

struct Surface {
    ComPtr<IDXGISwapChain2> swap;
    UniqueHandle frame_ready;
    ComPtr<IDCompositionDevice> composition;
    ComPtr<IDCompositionTarget> target;
    ComPtr<ID2D1DeviceContext> context;
    ComPtr<ID2D1Bitmap1> back_buffer;

    Surface(HWND owner, HWND popup, UINT side, float scale, SplashTrace* trace) {
        const auto monitor = MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIFactory2> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        const auto adapter = monitor_adapter(factory.Get(), monitor);
        ComPtr<ID3D11Device> device;
        check(D3D11CreateDevice(adapter.Get(), adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr));
        ComPtr<IDXGIDevice> dxgi;
        check(device.As(&dxgi));
        if (trace) trace->display(dxgi.Get(), monitor);

        const DXGI_SWAP_CHAIN_DESC1 desc{
            .Width = side, .Height = side, .Format = DXGI_FORMAT_B8G8R8A8_UNORM,
            .SampleDesc = {1, 0}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2,
            .Scaling = DXGI_SCALING_STRETCH, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
            .AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED, .Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT,
        };
        ComPtr<IDXGISwapChain1> chain;
        check(factory->CreateSwapChainForComposition(device.Get(), &desc, nullptr, &chain));
        check(chain.As(&swap));
        check(swap->SetMaximumFrameLatency(1));
        frame_ready.reset(swap->GetFrameLatencyWaitableObject());
        if (!frame_ready.valid()) throw E_FAIL;

        check(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&composition)));
        check(composition->CreateTargetForHwnd(popup, TRUE, &target));
        ComPtr<IDCompositionVisual> visual;
        check(composition->CreateVisual(&visual));
        check(visual->SetContent(swap.Get()));
        const DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;
        if (SUCCEEDED(DwmSetWindowAttribute(popup, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners)))) {
            ComPtr<IDCompositionRectangleClip> clip;
            check(composition->CreateRectangleClip(&clip));
            check(clip->SetLeft(0.f));
            check(clip->SetTop(0.f));
            check(clip->SetRight(static_cast<float>(side)));
            check(clip->SetBottom(static_cast<float>(side)));
            const float radius = 8.f * scale;
            check(clip->SetTopLeftRadiusX(radius));
            check(clip->SetTopLeftRadiusY(radius));
            check(clip->SetTopRightRadiusX(radius));
            check(clip->SetTopRightRadiusY(radius));
            check(clip->SetBottomLeftRadiusX(radius));
            check(clip->SetBottomLeftRadiusY(radius));
            check(clip->SetBottomRightRadiusX(radius));
            check(clip->SetBottomRightRadiusY(radius));
            check(visual->SetClip(clip.Get()));
        }
        check(target->SetRoot(visual.Get()));

        ComPtr<ID2D1Device> d2d;
        check(D2D1CreateDevice(dxgi.Get(), nullptr, &d2d));
        check(d2d->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context));
        context->SetDpi(96.f, 96.f);
        ComPtr<IDXGISurface> buffer;
        check(swap->GetBuffer(0, IID_PPV_ARGS(&buffer)));
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
            D2D1::PixelFormat(desc.Format, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
        check(context->CreateBitmapFromDxgiSurface(buffer.Get(), &props, &back_buffer));
    }
};

D2D1_COLOR_F color(const Json& hex, float alpha = 1.f) {
    const auto& text = hex.get_ref<const std::string&>();
    return D2D1::ColorF(std::stoul(text.substr(1), nullptr, 16), alpha);
}

void set_diagonal(ID2D1Effect* effect, float r, float g, float b, float a) {
    D2D1_MATRIX_5X4_F matrix{};
    matrix._11 = r;
    matrix._22 = g;
    matrix._33 = b;
    matrix._44 = a;
    check(effect->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, matrix));
}

float phase(float ms, float start, float end) {
    return std::clamp((ms - start) / (end - start), 0.f, 1.f);
}

float progress(float ms, float start, float end) {
    const float t = phase(ms, start, end);
    return t * t * (3.f - 2.f * t);
}

float ease_out(float ms, float start, float end) {
    const float back = 1.f - phase(ms, start, end);
    return 1.f - back * back * back;
}

float minute_at(float ms) {
    const float u = phase(ms, 440.f, 980.f);
    const float w = 1.f - std::pow(1.f - u, 1.35f);
    return 360.f * (w * w * w * (w * (6.f * w - 15.f) + 10.f));
}

float rim_rotation(float ms) {
    // Ease into a small overshoot, then settle exactly on the cardinal axes.
    if (ms >= 1130.f) return 2.6f * (1.f - progress(ms, 1130.f, assembly_ms));
    const float back = 1.f - phase(ms, 960.f, assembly_ms);
    return std::lerp(-46.f * back * back * back * back, 2.6f, progress(ms, 1085.f, 1130.f));
}

struct Ring {
    float radius, width;
};

struct Dial {
    ComPtr<ID2D1DeviceContext> context;
    ComPtr<ID2D1Factory> factory;
    ComPtr<ID2D1Bitmap1> shell_bitmap, ambient_bitmap, mask_bitmap, dial_bitmap;
    ComPtr<ID2D1SolidColorBrush> white, hub_void;
    ComPtr<ID2D1LinearGradientBrush> core_brush;
    ComPtr<ID2D1RadialGradientBrush> flare_brush;
    ComPtr<ID2D1Effect> halo, soft_glow, brightness;
    D2D1_RECT_F bounds{};
    D2D1_POINT_2F center{};
    float side, unit, base_brightness;
    Ring outer, middle, inner;
    float hub_radius, void_radius, minute_length, hour_length, hand_width, hour_reference, hour_ratio;
    float connector_inner, connector_outer, connector_width;
    std::array<D2D1_POINT_2F, 4> directions{};

    Dial(Surface& surface, float scale) : context(surface.context) {
        const auto spec = Json::parse(dial_spec);
        const auto size = surface.back_buffer->GetPixelSize();
        context->GetFactory(&factory);
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            surface.back_buffer->GetPixelFormat(), 96.f, 96.f);
        for (auto* bitmap : {shell_bitmap.GetAddressOf(), ambient_bitmap.GetAddressOf(),
                             mask_bitmap.GetAddressOf(), dial_bitmap.GetAddressOf()})
            check(context->CreateBitmap(size, nullptr, 0, &props, bitmap));

        side = static_cast<float>(size.width);
        bounds = {0.f, 0.f, side, side};
        const auto& layout = spec["layout"];
        const float logical = side / scale;
        const auto& points = layout["breakpoints"];
        const auto& breakpoint = *std::find_if(points.begin(), points.end(), [logical](const Json& point) {
            return !point.contains("max") || logical <= point["max"].get<float>();
        });
        const float area = side - breakpoint["reserved"].get<float>() * scale;
        center = {side * .5f, breakpoint["head"].get<float>() * scale + area * .5f};
        unit = std::min(area - layout["dialPadding"].get<float>() * scale, layout["maxDial"].get<float>() * scale)
             / spec["viewBox"][2].get<float>();
        base_brightness = spec["brightness"].get<float>();
        const auto ring = [this](const Json& values) {
            return Ring{values[0].get<float>() * unit, values[1].get<float>() * unit};
        };
        outer = ring(spec["rings"]["outer"]);
        middle = ring(spec["rings"]["middle"]);
        inner = ring(spec["rings"]["inner"]);
        const auto& hub = spec["hub"];
        hub_radius = hub["radius"].get<float>() * unit;
        void_radius = hub["voidRadius"].get<float>() * unit;
        const auto& hands = spec["hands"];
        minute_length = hands["minute"].get<float>() * unit;
        hour_length = hands["hour"].get<float>() * unit;
        hand_width = hands["width"].get<float>() * unit;
        hour_reference = hands["hourReference"].get<float>();
        hour_ratio = hands["hourRatio"].get<float>();
        const auto& connector = spec["connector"];
        connector_inner = connector["inner"].get<float>() * unit;
        connector_outer = connector["outer"].get<float>() * unit;
        connector_width = connector["width"].get<float>() * unit;
        for (size_t i = 0; i < directions.size(); ++i) {
            const float angle = connector["angles"][i].get<float>() * pi / 180.f;
            directions[i] = {std::sin(angle), -std::cos(angle)};
        }

        check(context->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &white));
        check(context->CreateSolidColorBrush(color(hub["voidColor"]), &hub_void));
        const auto& core = spec["core"];
        const float cy = spec["center"].get<float>();
        const D2D1_POINT_2F start{center.x, center.y + (core["y1"].get<float>() - cy) * unit};
        const D2D1_POINT_2F end{center.x, center.y + (core["y2"].get<float>() - cy) * unit};
        check(context->CreateLinearGradientBrush({start, end}, stops(core["stops"]).Get(), &core_brush));
        // Hollow ring flare keeps the hub center clear while glowing warmly around the ring.
        const auto flare = gradient({{0.f, D2D1::ColorF(0xfff8e8, 0.f)},
                                     {.13f, D2D1::ColorF(0xfff8e8, 0.f)},
                                     {.23f, D2D1::ColorF(0xfff8e8, .92f)},
                                     {.44f, D2D1::ColorF(0xf7c986, .42f)},
                                     {1.f, D2D1::ColorF(0xe39755, 0.f)}});
        check(context->CreateRadialGradientBrush({center, {}, 58.f * unit, 58.f * unit}, flare.Get(), &flare_brush));
        halo = glow(spec["halo"]);
        soft_glow = glow(spec["softGlow"]);
        brightness = color_matrix();
        brightness->SetInput(0, dial_bitmap.Get());
        backgrounds(spec["background"], area);
    }

    ComPtr<ID2D1GradientStopCollection1> gradient(const std::vector<D2D1_GRADIENT_STOP>& values) const {
        ComPtr<ID2D1GradientStopCollection1> collection;
        check(context->CreateGradientStopCollection(values.data(), static_cast<UINT32>(values.size()),
            D2D1_COLOR_SPACE_SRGB, D2D1_COLOR_SPACE_SRGB, D2D1_BUFFER_PRECISION_8BPC_UNORM,
            D2D1_EXTEND_MODE_CLAMP, D2D1_COLOR_INTERPOLATION_MODE_PREMULTIPLIED, &collection));
        return collection;
    }

    ComPtr<ID2D1GradientStopCollection1> stops(const Json& entries) const {
        std::vector<D2D1_GRADIENT_STOP> values;
        for (const auto& entry : entries) {
            const float alpha = entry.size() == 3 ? entry[2].get<float>() : 1.f;
            values.push_back({entry[0].get<float>(), color(entry[1], alpha)});
        }
        return gradient(values);
    }

    void backgrounds(const Json& background, float area) const {
        // CSS gradient endpoints are projections of the far corners onto the gradient line.
        const auto& linear = background["linear"];
        const float angle = linear["angle"].get<float>() * pi / 180.f;
        const float x = std::sin(angle), y = -std::cos(angle);
        const float half = side * .5f;
        const float extent = half * (std::abs(x) + std::abs(y));
        const D2D1_POINT_2F start{half - x * extent, half - y * extent};
        const D2D1_POINT_2F end{half + x * extent, half + y * extent};
        ComPtr<ID2D1LinearGradientBrush> plate;
        check(context->CreateLinearGradientBrush({start, end}, stops(linear["stops"]).Get(), &plate));

        const auto& radial = background["radial"];
        const float cx = radial["cx"].get<float>() * side, cy = radial["cy"].get<float>() * side;
        const float radius = std::hypot(std::max(cx, side - cx), std::max(cy, side - cy)) * radial["stop"].get<float>();
        const auto copper = gradient({{0.f, color(radial["color"], radial["alpha"].get<float>())},
                                      {1.f, color(radial["color"], 0.f)}});
        ComPtr<ID2D1RadialGradientBrush> warmth, ambient;
        check(context->CreateRadialGradientBrush({{cx, cy}, {}, radius, radius}, copper.Get(), &warmth));
        check(context->CreateRadialGradientBrush({center, {}, half, area * .5f},
            stops(background["ambient"]["stops"]).Get(), &ambient));

        context->BeginDraw();
        context->SetTarget(shell_bitmap.Get());
        context->FillRectangle(bounds, plate.Get());
        context->FillRectangle(bounds, warmth.Get());
        context->SetTarget(ambient_bitmap.Get());
        context->Clear();
        context->FillRectangle(bounds, ambient.Get());
        check(context->EndDraw());
    }

    ComPtr<ID2D1Effect> color_matrix() const {
        ComPtr<ID2D1Effect> matrix;
        check(context->CreateEffect(CLSID_D2D1ColorMatrix, &matrix));
        // STRAIGHT applies the matrix directly to premultiplied channels without un/re-premultiplying.
        check(matrix->SetValue(D2D1_COLORMATRIX_PROP_ALPHA_MODE, D2D1_COLORMATRIX_ALPHA_MODE_STRAIGHT));
        return matrix;
    }

    ComPtr<ID2D1Effect> glow(const Json& spec) const {
        ComPtr<ID2D1Effect> blur;
        check(context->CreateEffect(CLSID_D2D1GaussianBlur, &blur));
        blur->SetInput(0, mask_bitmap.Get());
        check(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, spec["blur"].get<float>() * unit));
        check(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY));
        check(blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_SOFT));
        auto matrix = color_matrix();
        matrix->SetInputEffect(0, blur.Get());
        const auto rgb = color(spec["color"]);
        const float opacity = spec["opacity"].get<float>();
        set_diagonal(matrix.Get(), rgb.r * opacity, rgb.g * opacity, rgb.b * opacity, opacity);
        return matrix;
    }

    ComPtr<ID2D1PathGeometry> wedge(float inner_r, float outer_r, float start_deg, float end_deg) const {
        const float a0 = start_deg * pi / 180.f;
        const float a1 = end_deg * pi / 180.f;
        const auto pt = [&](float r, float a) {
            return D2D1::Point2F(center.x + r * std::sin(a), center.y - r * std::cos(a));
        };
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        check(factory->CreatePathGeometry(&path));
        check(path->Open(&sink));
        sink->BeginFigure(pt(inner_r, a0), D2D1_FIGURE_BEGIN_FILLED);
        sink->AddLine(pt(outer_r, a0));
        sink->AddArc(D2D1::ArcSegment(pt(outer_r, a1), {outer_r, outer_r}, 0.f,
            D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->AddLine(pt(inner_r, a1));
        sink->AddArc(D2D1::ArcSegment(pt(inner_r, a0), {inner_r, inner_r}, 0.f,
            D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
        check(sink->Close());
        return path;
    }

    void draw(ID2D1Bitmap1* back_buffer, float ms, float light, float plate_opacity) const {
        const float hub_scale = .15f + .85f * ease_out(ms, 0.f, 105.f);
        const float hub_alpha = ease_out(ms, 0.f, 75.f);
        const float hub_mid = (hub_radius + void_radius) * .5f;
        const float flare_alpha = ease_out(ms, 0.f, 110.f) * (1.f - progress(ms, 180.f, 390.f));
        const float inner_radius = std::lerp(26.f * unit, inner.radius, ease_out(ms, 75.f, 380.f));
        const float inner_alpha = progress(ms, 75.f, 195.f);

        // Sweep the hour before the resting pose, then use the SVG's exact resting angles.
        const float hands_alpha = progress(ms, 410.f, 500.f);
        const float minute_angle = ms < 980.f ? minute_at(ms) : 0.f;
        const float hour_angle = ms < 980.f ? hour_reference + (minute_angle - 360.f) * hour_ratio : hour_reference;
        const float trail_deg = ms < 980.f ? std::clamp(minute_angle - minute_at(ms - 18.f), 0.f, 52.f) : 0.f;

        const float rim_alpha = progress(ms, 960.f, 1070.f);
        const float rim_scale = 1.f + .16f * (1.f - ease_out(ms, 960.f, 1210.f));
        const float rim_angle = rim_rotation(ms);
        constexpr int trail_slices = 14;
        std::array<ComPtr<ID2D1PathGeometry>, trail_slices> trail_geoms;
        const bool draw_trail = hands_alpha > 0.f && trail_deg > 1.2f;
        if (draw_trail) {
            const float step = trail_deg / trail_slices;
            for (int i = 0; i < trail_slices; ++i) {
                const float a0 = minute_angle - trail_deg + step * static_cast<float>(i);
                const float a1 = (i + 1 == trail_slices) ? minute_angle : a0 + step + .18f;
                trail_geoms[static_cast<size_t>(i)] = wedge(hub_radius, minute_length, a0, a1);
            }
        }
        const auto artwork = [&](ID2D1Brush* brush, bool mask) {
            if (rim_alpha > 0.f) {
                brush->SetOpacity(rim_alpha);
                context->SetTransform(D2D1::Matrix3x2F::Scale(rim_scale, rim_scale, center) *
                                      D2D1::Matrix3x2F::Rotation(rim_angle, center));
                context->DrawEllipse({center, outer.radius, outer.radius}, brush, outer.width);
                context->DrawEllipse({center, middle.radius, middle.radius}, brush, middle.width);
                for (const auto axis : directions) {
                    context->DrawLine({center.x + axis.x * connector_inner, center.y + axis.y * connector_inner},
                                      {center.x + axis.x * connector_outer, center.y + axis.y * connector_outer},
                                      brush, connector_width);
                }
                context->SetTransform(D2D1::Matrix3x2F::Identity());
            }
            if (inner_alpha > 0.f) {
                brush->SetOpacity(inner_alpha);
                context->DrawEllipse({center, inner_radius, inner_radius}, brush, inner.width);
            }
            if (hands_alpha > 0.f) {
                // Rotate the brush with the hand, just like the SVG group's user space.
                const auto hand = [&](float angle, float start, float length) {
                    context->SetTransform(D2D1::Matrix3x2F::Rotation(angle, center));
                    context->DrawLine({center.x, center.y - start}, {center.x, center.y - length}, brush, hand_width);
                };
                if (draw_trail) {
                    context->SetTransform(D2D1::Matrix3x2F::Identity());
                    for (int i = 0; i < trail_slices; ++i) {
                        const float t = (static_cast<float>(i) + .5f) / trail_slices;
                        brush->SetOpacity(hands_alpha * .42f * t * t);
                        context->FillGeometry(trail_geoms[static_cast<size_t>(i)].Get(), brush);
                    }
                }
                brush->SetOpacity(hands_alpha);
                hand(minute_angle, hub_mid, minute_length);
                hand(hour_angle, hub_mid, hour_length);
                context->SetTransform(D2D1::Matrix3x2F::Identity());
            }
            // The glow uses the solid SVG hub. The visible ring leaves the desktop behind the hole.
            brush->SetOpacity(hub_alpha);
            if (mask) {
                const float radius = hub_radius * hub_scale;
                context->FillEllipse({center, radius, radius}, brush);
            } else {
                const float radius = hub_mid * hub_scale;
                context->DrawEllipse({center, radius, radius}, brush, (hub_radius - void_radius) * hub_scale);
            }
            brush->SetOpacity(1.f);
        };

        set_diagonal(brightness.Get(), light, light, light, 1.f);
        context->BeginDraw();
        context->SetTarget(mask_bitmap.Get());
        context->Clear();
        artwork(white.Get(), true);

        context->SetTarget(dial_bitmap.Get());
        context->Clear();
        const D2D1_POINT_2F origin{0.f, 0.f};
        context->DrawImage(halo.Get(), origin, bounds);
        context->DrawImage(soft_glow.Get(), origin, bounds);
        artwork(core_brush.Get(), false);
        if (flare_alpha > 0.f) {
            const float flare_scale = .35f + .65f * ease_out(ms, 0.f, 140.f);
            context->SetTransform(D2D1::Matrix3x2F::Scale(flare_scale, flare_scale, center));
            flare_brush->SetOpacity(flare_alpha);
            context->FillEllipse({center, 58.f * unit, 58.f * unit}, flare_brush.Get());
            context->SetTransform(D2D1::Matrix3x2F::Identity());
        }
        hub_void->SetOpacity(plate_opacity);
        context->FillEllipse({center, void_radius, void_radius}, hub_void.Get());

        context->SetTarget(back_buffer);
        context->Clear();
        if (plate_opacity > 0.f) {
            context->DrawBitmap(shell_bitmap.Get(), bounds, plate_opacity, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
            context->DrawBitmap(ambient_bitmap.Get(), bounds, plate_opacity, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        }
        context->DrawImage(brightness.Get(), origin, bounds);
        check(context->EndDraw());
    }
};
} // namespace

LRESULT CALLBACK StartupSplash::popup_proc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    switch (msg) {
        case WM_NCCREATE:
            SetWindowLongPtrW(window, GWLP_USERDATA,
                reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
            break;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT:
            ValidateRect(window, nullptr);
            return 0;
        case WM_NCHITTEST: return HTTRANSPARENT;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATEANDEAT;
        case WM_NCDESTROY: {
            auto* splash = reinterpret_cast<StartupSplash*>(GetWindowLongPtrW(window, GWLP_USERDATA));
            if (splash) splash->popup_ = nullptr;
            SetWindowLongPtrW(window, GWLP_USERDATA, 0);
            break;
        }
    }
    return DefWindowProcW(window, msg, w, l);
}

std::unique_ptr<StartupSplash> StartupSplash::create(HWND owner) {
    BOOL animate = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
    if (!animate) return {};
    const auto instance = GetModuleHandleW(nullptr);
    const WNDCLASSW popup_type{
        .lpfnWndProc = popup_proc,
        .hInstance = instance,
        .hbrBackground = nullptr,
        .lpszClassName = popup_class,
    };
    if (!RegisterClassW(&popup_type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return {};
    std::unique_ptr<StartupSplash> splash(new StartupSplash);
    if (!splash->stop_event_.valid() || !splash->begin_event_.valid()) return {};
    RECT bounds{};
    GetWindowRect(owner, &bounds);
    splash->side_ = bounds.right - bounds.left;
    splash->dpi_ = GetDpiForWindow(owner);
    splash->popup_ = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW |
        WS_EX_TRANSPARENT, popup_class, nullptr, WS_POPUP, bounds.left, bounds.top, splash->side_, splash->side_,
        owner, nullptr, instance, splash.get());
    if (!splash->popup_) return {};
    wchar_t trace[2]{};
    if (GetEnvironmentVariableW(L"TIMETRANSLE_SPLASH_TRACE", trace, 2) == 1 && trace[0] == L'1')
        splash->trace_ = std::make_unique<SplashTrace>();
    splash->renderer_ = std::thread(&StartupSplash::render, splash.get(), owner, splash->popup_);
    return splash;
}

StartupSplash::~StartupSplash() {
    // The message loop normally reaches here with an already-signaled thread handle.
    if (renderer_.joinable()) {
        SetEvent(stop_event_.get());
        renderer_.join();
    }
    if (popup_) DestroyWindow(popup_);
    if (trace_) trace_->report(dpi_, side_);
}

void StartupSplash::window_ready() {
    if (trace_) trace_->window_ready = qpc();
    web_ready_.store(true);
}

void StartupSplash::window_shown() {
    if (trace_) trace_->window_shown = qpc();
}

void StartupSplash::web_painted(bool timeout) {
    const auto now = qpc();
    if (trace_) {
        trace_->window_painted = now;
        trace_->paint_timeout = timeout;
    }
    painted_at_.store(now);
}

void StartupSplash::stop() {
    if (trace_) trace_->handoff = qpc();
    SetEvent(stop_event_.get());
}

void StartupSplash::render(HWND owner, HWND popup) {
    const auto notify = [owner](Signal signal) {
        PostMessageW(owner, message, static_cast<WPARAM>(signal), 0);
    };
    const auto wait = [this](HANDLE event) {
        const HANDLE handles[]{stop_event_.get(), event};
        const auto result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (result == WAIT_FAILED) throw E_FAIL;
        return result == WAIT_OBJECT_0 + 1;
    };

    const auto run = [&] {
        const float scale = static_cast<float>(dpi_) / 96.f;
        Surface surface(owner, popup, static_cast<UINT>(side_), scale, trace_.get());
        Dial dial(surface, scale);
        const auto submit = [&](LONGLONG start, float ms, float light, float plate_opacity) {
            dial.draw(surface.back_buffer.Get(), ms, light, plate_opacity);
            const bool record = start != 0 && trace_;
            const auto present = record ? qpc() : 0;
            check(surface.swap->Present(1, 0));
            if (record) trace_->frames.push_back({start, present, qpc()});
        };

        if (!wait(surface.frame_ready.get())) return;
        submit(0, 0.f, 1.f, 0.f);
        check(surface.composition->Commit());
        if (trace_) trace_->primed = qpc();
        notify(Signal::primed);
        if (!wait(begin_event_.get())) return;
        const auto origin = qpc();
        LONGLONG reveal_origin = 0;
        float reveal_start_light = 1.f;
        float plate_opacity = 0.f;
        bool opaque_sent = false;
        while (wait(surface.frame_ready.get())) {
            // Only uncover the main window after DXGI has accepted the fully opaque frame.
            if (plate_opacity >= 1.f && !opaque_sent) {
                if (trace_) trace_->plate_opaque = qpc();
                notify(Signal::opaque);
                opaque_sent = true;
            }
            const auto start = qpc();
            const float ms = static_cast<float>(milliseconds(start - origin));
            float light = 1.f;
            if (ms >= assembly_ms) {
                if (web_ready_.load()) {
                    if (!reveal_origin) {
                        reveal_origin = start;
                        const float breath = (ms - assembly_ms) * (2.f * pi / 2000.f);
                        reveal_start_light = .97f + .03f * std::cos(breath);
                    }
                    const float elapsed = static_cast<float>(milliseconds(start - reveal_origin));
                    plate_opacity = progress(elapsed, 0.f, reveal_ms);
                    light = std::lerp(reveal_start_light, dial.base_brightness, plate_opacity);
                } else {
                    const float breath = (ms - assembly_ms) * (2.f * pi / 2000.f);
                    light = .97f + .03f * std::cos(breath);
                }
            }
            const bool settled = opaque_sent && painted_at_.load() != 0;
            submit(start, ms, light, plate_opacity);
            if (settled) {
                check(DwmFlush());
                if (trace_) trace_->dial_settled = qpc();
                notify(Signal::settled);
                WaitForSingleObject(stop_event_.get(), INFINITE);
                return;
            }
        }
    };

    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        check(com);
        run();
    } catch (HRESULT) {
        notify(Signal::failed);
    }
    if (SUCCEEDED(com)) CoUninitialize();
}
} // namespace timetransle::controller
