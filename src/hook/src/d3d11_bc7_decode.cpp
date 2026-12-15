#include "savestate_hooks.hpp"
#include "d3d11_bc7_decode.hpp"
#include "module_imports.hpp"

#include <d3d11_1.h>
#include <wrl/client.h>

#pragma warning(push, 0)
#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"
#pragma warning(pop)

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <vector>

namespace timetransle::hook::d3d11_bc7 {
namespace {

using Microsoft::WRL::ComPtr;
constexpr GUID kBc7MetaGuid{0x998ec726, 0x877d, 0x496b, {0x9c, 0xf9, 0x16, 0x84, 0xb9, 0xe1, 0xe5, 0x09}};
constexpr UINT shared_flags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX |
    D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_DISPLAYABLE |
    D3D11_RESOURCE_MISC_SHARED_EXCLUSIVE_WRITER;

DXGI_FORMAT rgba_format(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_BC7_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_BC7_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case DXGI_FORMAT_BC7_TYPELESS: return DXGI_FORMAT_R8G8B8A8_TYPELESS;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool was_bc7(ID3D11Resource* resource) {
    DXGI_FORMAT meta{};
    UINT size = sizeof(meta);
    return SUCCEEDED(resource->GetPrivateData(kBc7MetaGuid, &size, &meta)) &&
           rgba_format(meta) != DXGI_FORMAT_UNKNOWN;
}

bool decode(const void* source, UINT pitch, UINT width, UINT height, std::uint8_t* rgba) {
    const UINT blocks_x = (width + 3) / 4;
    const UINT blocks_y = (height + 3) / 4;
    const UINT row_bytes = blocks_x * BCDEC_BC7_BLOCK_SIZE;
    if (!pitch) pitch = row_bytes;
    if (!source || pitch < row_bytes ||
        std::uint64_t{blocks_y - 1} * pitch + row_bytes > std::numeric_limits<std::size_t>::max()) return false;

    const UINT stride = width * 4;
    for (UINT by = 0; by < blocks_y; ++by) {
        const auto* row = static_cast<const std::uint8_t*>(source) + std::size_t{by} * pitch;
        for (UINT bx = 0; bx < blocks_x; ++bx) {
            const auto* block = row + bx * BCDEC_BC7_BLOCK_SIZE;
            auto* dst = rgba + by * 4 * stride + bx * 16;
            if (bx * 4 + 4 <= width && by * 4 + 4 <= height) {
                bcdec_bc7(block, dst, static_cast<int>(stride));
            } else {
                std::uint8_t edge[64];
                bcdec_bc7(block, edge, 16);
                const UINT bytes = std::min(4u, width - bx * 4) * 4;
                for (UINT y = 0; y < std::min(4u, height - by * 4); ++y)
                    std::memcpy(dst + y * stride, edge + y * 16, bytes);
            }
        }
    }
    return true;
}

using CreateTexture = HRESULT (STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*,
                                                  const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
using CreateView = HRESULT (STDMETHODCALLTYPE*)(ID3D11Device*, ID3D11Resource*,
                                               const D3D11_SHADER_RESOURCE_VIEW_DESC*, ID3D11ShaderResourceView**);
CreateTexture create_texture{};
CreateView create_view{};

HRESULT STDMETHODCALLTYPE hooked_create_texture(ID3D11Device* device, const D3D11_TEXTURE2D_DESC* desc,
                                                const D3D11_SUBRESOURCE_DATA* initial, ID3D11Texture2D** texture) {
    if (!savestate::is_enabled() || !desc || rgba_format(desc->Format) == DXGI_FORMAT_UNKNOWN ||
        (desc->Usage != D3D11_USAGE_DEFAULT && desc->Usage != D3D11_USAGE_IMMUTABLE) ||
        desc->CPUAccessFlags || desc->SampleDesc.Count > 1 || (desc->MiscFlags & shared_flags) ||
        !desc->Width || !desc->Height || desc->Width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc->Height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || desc->ArraySize > D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION ||
        desc->MipLevels > D3D11_REQ_MIP_LEVELS)
        return create_texture(device, desc, initial, texture);

    auto rewritten = *desc;
    rewritten.Format = rgba_format(desc->Format);
    std::vector<D3D11_SUBRESOURCE_DATA> data;
    std::vector<std::uint8_t> rgba;
    if (initial) {
        const UINT levels = desc->MipLevels ? desc->MipLevels :
            static_cast<UINT>(std::bit_width(std::max(desc->Width, desc->Height)));
        const UINT slices = std::max(1u, desc->ArraySize);
        std::uint64_t slice_bytes = 0;
        for (UINT mip = 0; mip < levels; ++mip)
            slice_bytes += std::max(1u, desc->Width >> mip) * std::max(1u, desc->Height >> mip) * 4;
        if (slice_bytes * slices > rgba.max_size()) return create_texture(device, desc, initial, texture);
        try {
            data.resize(levels * slices);
            rgba.resize(static_cast<std::size_t>(slice_bytes * slices));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }

        auto* dst = rgba.data();
        for (UINT i = 0; i < levels * slices; ++i) {
            const UINT mip = i % levels;
            const UINT w = std::max(1u, desc->Width >> mip);
            const UINT h = std::max(1u, desc->Height >> mip);
            if (!decode(initial[i].pSysMem, initial[i].SysMemPitch, w, h, dst))
                return create_texture(device, desc, initial, texture);
            data[i] = {dst, w * 4, w * h * 4};
            dst += data[i].SysMemSlicePitch;
        }
    }
    const HRESULT hr = create_texture(device, &rewritten, initial ? data.data() : nullptr, texture);
    if (SUCCEEDED(hr) && texture && *texture) {
        const DXGI_FORMAT meta = desc->Format;
        if (FAILED((*texture)->SetPrivateData(kBc7MetaGuid, sizeof(meta), &meta))) {
            (*texture)->Release();
            *texture = nullptr;
            return create_texture(device, desc, initial, texture);
        }
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE hooked_create_view(ID3D11Device* device, ID3D11Resource* resource,
                                             const D3D11_SHADER_RESOURCE_VIEW_DESC* desc,
                                             ID3D11ShaderResourceView** view) {
    if (!resource || !desc || rgba_format(desc->Format) == DXGI_FORMAT_UNKNOWN ||
        !was_bc7(resource)) return create_view(device, resource, desc, view);
    auto rewritten = *desc;
    rewritten.Format = rgba_format(desc->Format);
    return create_view(device, resource, &rewritten, view);
}

using Update = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*,
                                        const void*, UINT, UINT);
using Update1 = void (STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT, const D3D11_BOX*,
                                         const void*, UINT, UINT, UINT);
Update update{};
Update1 update1{};

void upload(auto original, auto* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box,
            const void* source, UINT pitch, UINT depth_pitch, auto... flags) {
    const auto forward = [&] { original(context, resource, subresource, box, source, pitch, depth_pitch, flags...); };
    if (!resource || !source) return forward();
    D3D11_RESOURCE_DIMENSION dim{};
    resource->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D || !was_bc7(resource)) return forward();

    ComPtr<ID3D11Texture2D> texture;
    if (FAILED(resource->QueryInterface(IID_PPV_ARGS(&texture)))) return forward();
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    const UINT mip = subresource % std::max(1u, desc.MipLevels);
    UINT w = std::max(1u, desc.Width >> mip);
    UINT h = std::max(1u, desc.Height >> mip);
    D3D11_BOX clamped{};
    if (box) {
        if (box->left >= box->right || box->top >= box->bottom || box->front >= box->back) return forward();
        // DxLib rounds the last BC block out to 4x4 even for 2x2 and 1x1 mips.
        clamped = *box;
        clamped.right = std::min(clamped.right, w);
        clamped.bottom = std::min(clamped.bottom, h);
        if (clamped.left >= clamped.right || clamped.top >= clamped.bottom) return forward();
        w = clamped.right - clamped.left;
        h = clamped.bottom - clamped.top;
    }

    std::vector<std::uint8_t> rgba;
    try {
        rgba.resize(w * h * 4);
    } catch (const std::bad_alloc&) {
        return;
    }
    if (decode(source, pitch, w, h, rgba.data()))
        original(context, resource, subresource, box ? &clamped : nullptr, rgba.data(), w * 4, w * h * 4, flags...);
}

void STDMETHODCALLTYPE hooked_update(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource,
                                     const D3D11_BOX* box, const void* source, UINT pitch, UINT depth_pitch) {
    upload(update, context, resource, subresource, box, source, pitch, depth_pitch);
}

void STDMETHODCALLTYPE hooked_update1(ID3D11DeviceContext1* context, ID3D11Resource* resource, UINT subresource,
                                      const D3D11_BOX* box, const void* source, UINT pitch, UINT depth_pitch, UINT flags) {
    upload(update1, context, resource, subresource, box, source, pitch, depth_pitch, flags);
}

SRWLOCK hook_lock = SRWLOCK_INIT;
decltype(&D3D11CreateDevice) create_device{};
decltype(&D3D11CreateDeviceAndSwapChain) create_device_and_swap_chain{};

void hook_device(ID3D11Device** device_out, ID3D11DeviceContext** context_out, IDXGISwapChain** chain_out) {
    ComPtr<ID3D11Device> device = device_out ? *device_out : nullptr;
    if (!device && chain_out && *chain_out) (*chain_out)->GetDevice(IID_PPV_ARGS(&device));
    if (!device) return;
    ComPtr<ID3D11DeviceContext> context = context_out ? *context_out : nullptr;
    if (!context) device->GetImmediateContext(&context);
    if (!context) return;
    ComPtr<ID3D11DeviceContext1> context1;
    context.As(&context1);

    AcquireSRWLockExclusive(&hook_lock);
    // SDK d3d11.h / d3d11_1.h: ID3D11DeviceVtbl[5,7], ID3D11DeviceContextVtbl[48],
    // ID3D11DeviceContext1Vtbl[116]. Enable rewriting only after views and uploads are hooked.
    auto** device_table = *reinterpret_cast<void***>(device.Get());
    auto* upload_target = (*reinterpret_cast<void***>(context.Get()))[48];
    auto* upload1_target = context1 ? (*reinterpret_cast<void***>(context1.Get()))[116] : nullptr;
    if (install_non_windows_hook(device_table[7], hooked_create_view, create_view) &&
        install_non_windows_hook(upload_target, hooked_update, update) &&
        (!upload1_target || upload1_target == upload_target ||
         install_non_windows_hook(upload1_target, hooked_update1, update1))) {
        install_non_windows_hook(device_table[5], hooked_create_texture, create_texture);
    }
    ReleaseSRWLockExclusive(&hook_lock);
}

HRESULT WINAPI hooked_create_device(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver, HMODULE software, UINT flags,
                                    const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, ID3D11Device** device,
                                    D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    const HRESULT hr = create_device(adapter, driver, software, flags, levels, count, sdk, device, level, context);
    if (SUCCEEDED(hr) && savestate::is_enabled()) hook_device(device, context, nullptr);
    return hr;
}

HRESULT WINAPI hooked_create_device_and_swap_chain(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT count, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** chain, ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context) {
    const HRESULT hr = create_device_and_swap_chain(adapter, driver, software, flags, levels, count, sdk,
                                                    desc, chain, device, level, context);
    if (SUCCEEDED(hr) && savestate::is_enabled()) hook_device(device, context, chain);
    return hr;
}

}  // namespace

void hook_d3d11_exports(HMODULE module) noexcept {
    if (!module || !is_non_windows_module(module)) return;
    AcquireSRWLockExclusive(&hook_lock);
    install_non_windows_hook(std::bit_cast<void*>(GetProcAddress(module, "D3D11CreateDevice")),
                             hooked_create_device, create_device);
    install_non_windows_hook(std::bit_cast<void*>(GetProcAddress(module, "D3D11CreateDeviceAndSwapChain")),
                             hooked_create_device_and_swap_chain, create_device_and_swap_chain);
    ReleaseSRWLockExclusive(&hook_lock);
}

}  // namespace timetransle::hook::d3d11_bc7
