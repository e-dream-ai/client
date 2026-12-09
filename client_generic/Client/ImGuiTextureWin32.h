#pragma once
// A texture for an ImGui image in the Windows dialogs (the wizard, the settings and About),
// from straight-alpha RGBA pixels, with its whole mip chain.
//
// The images are much larger than they're drawn: the 1024 px logo shows at about 100 px.
// With one level, the bilinear sampler reads 4 of the ~100 source pixels under each screen
// pixel, and the edges come out jagged; with mips it reads from a level near the drawn size
// (imgui_impl_dx11's sampler is MIN_MAG_MIP_LINEAR). The levels are made here, on the CPU,
// so this needs no device context and runs on any thread.

#include <d3d11.h>

#include <cstdint>
#include <vector>

static HRESULT CreateSrvFromRgba(ID3D11Device* device, const uint8_t* rgba, UINT w, UINT h,
                                 ID3D11ShaderResourceView** outSrv)
{
    if (!device || !rgba || !outSrv || w == 0 || h == 0)
        return E_INVALIDARG;

    // Level 0 is the image; each next level halves it (at least 1 px), each pixel the
    // alpha-weighted average of the 2x2 (or fewer, at an odd edge) under it, so transparent
    // pixels don't darken the edges.
    std::vector<std::vector<uint8_t>> levels;
    std::vector<UINT> widths{w}, heights{h};
    levels.emplace_back(rgba, rgba + static_cast<size_t>(w) * h * 4);
    while (widths.back() > 1 || heights.back() > 1)
    {
        const UINT sw = widths.back(), sh = heights.back();
        const UINT dw = sw > 1 ? sw / 2 : 1, dh = sh > 1 ? sh / 2 : 1;
        const std::vector<uint8_t>& src = levels.back();
        std::vector<uint8_t> dst(static_cast<size_t>(dw) * dh * 4);
        for (UINT y = 0; y < dh; y++)
            for (UINT x = 0; x < dw; x++)
            {
                uint32_t sum[3] = {0, 0, 0}, alpha = 0, count = 0;
                for (UINT sy = y * 2; sy < (std::min)(y * 2 + 2, sh); sy++)
                    for (UINT sx = x * 2; sx < (std::min)(x * 2 + 2, sw); sx++)
                    {
                        const uint8_t* p = &src[(static_cast<size_t>(sy) * sw + sx) * 4];
                        for (int c = 0; c < 3; c++)
                            sum[c] += p[c] * p[3];
                        alpha += p[3];
                        count++;
                    }
                uint8_t* d = &dst[(static_cast<size_t>(y) * dw + x) * 4];
                for (int c = 0; c < 3; c++)
                    d[c] = alpha ? static_cast<uint8_t>((sum[c] + alpha / 2) / alpha) : 0;
                d[3] = static_cast<uint8_t>((alpha + count / 2) / count);
            }
        levels.push_back(std::move(dst));
        widths.push_back(dw);
        heights.push_back(dh);
    }

    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = static_cast<UINT>(levels.size());
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<D3D11_SUBRESOURCE_DATA> subs(levels.size());
    for (size_t i = 0; i < levels.size(); i++)
    {
        subs[i].pSysMem = levels[i].data();
        subs[i].SysMemPitch = widths[i] * 4;
    }

    ID3D11Texture2D* tex = nullptr;
    HRESULT hr = device->CreateTexture2D(&desc, subs.data(), &tex);
    if (FAILED(hr))
        return hr;
    hr = device->CreateShaderResourceView(tex, nullptr, outSrv);
    tex->Release();
    return hr;
}

// Draw callback: binds a trilinear sampler that reads every mip level, made once per device.
static void BindMipmapSampler(const ImDrawList*, const ImDrawCmd*)
{
    auto* state = static_cast<ImGui_ImplDX11_RenderState*>(ImGui::GetPlatformIO().Renderer_RenderState);
    if (!state || !state->Device || !state->DeviceContext)
        return;
    static ID3D11Device* s_device = nullptr;
    static ID3D11SamplerState* s_sampler = nullptr;
    if (s_device != state->Device)
    {
        if (s_sampler)
            s_sampler->Release();
        s_sampler = nullptr;
        s_device = state->Device;
        D3D11_SAMPLER_DESC desc = {};
        desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.ComparisonFunc = D3D11_COMPARISON_ALWAYS;
        desc.MinLOD = 0.f;
        desc.MaxLOD = D3D11_FLOAT32_MAX;
        s_device->CreateSamplerState(&desc, &s_sampler);
    }
    if (s_sampler)
        state->DeviceContext->PSSetSamplers(0, 1, &s_sampler);
}

// Images drawn to `drawList` between these two read the mip levels (see the top).
static void BeginMipmappedImages(ImDrawList* drawList)
{
    drawList->AddCallback(BindMipmapSampler, nullptr);
}

static void EndMipmappedImages(ImDrawList* drawList)
{
    drawList->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
}
