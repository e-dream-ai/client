//
//  MetalShaders.metal
//  ScreenSaver
//
//  Created by Tibor Hencz on 26.9.2023.
//

#include <metal_stdlib>

#include "ShaderUniforms.h"

using namespace metal;

typedef struct
{
    float4 position [[position]];
    float2 uv;
} ColorInOut;

vertex ColorInOut quadPassVertex(uint vid [[vertex_id]])
{
    float2 uv = float2((vid << 1) & 2, vid & 2);
    float4 position = float4(uv * float2(2, -2) + float2(-1, 1), 1, 1);

    ColorInOut out;
    out.position = position;
    out.uv = uv;
    return out;
}

fragment float4 texture_fragment_YUV2(ColorInOut vert [[stage_in]],
                                      texture2d<float, access::sample> yTexture
                                      [[texture(0)]],
                                      texture2d<float, access::sample> uvTexture
                                      [[texture(1)]])
{
    float3x3 colorMatrix = float3x3(float3(1, 1, 1), float3(0, -0.344, 1.770),
                                    float3(1.403, -0.714, 0));
    constexpr sampler s(address::repeat, filter::linear);
    //return yTexture.sample(s, vert.uv);
    float3 yuv;
    yuv.x = yTexture.sample(s, vert.uv).x;
    yuv.yz = uvTexture.sample(s, vert.uv).xy;
    float3 rgb = colorMatrix * yuv;
    return float4(rgb, 1);
}

fragment float4 drawTextureFragment(ColorInOut vert [[stage_in]],
                                    texture2d<float, access::sample> texture
                                    [[texture(0)]],
                                    constant QuadUniforms& uniforms
                                    [[buffer(0)]])
{
    constexpr sampler s(address::clamp_to_zero, filter::linear);
    float2 adjustedUV = (vert.uv - uniforms.rect.xy) / uniforms.rect.zw;
    float alpha = uniforms.color.a * all(adjustedUV > 0 && adjustedUV < 1);
    adjustedUV = uniforms.uvRect.xy + adjustedUV * uniforms.uvRect.zw;
    float4 color = texture.sample(s, adjustedUV).zyxw;
    color.rgb += uniforms.brightness;
    return float4(color.rgb * uniforms.color.rgb, alpha * color.a);
}

// Rotate texture-sampling coordinates about the (0.5, 0.5) center so a portrait
// display can show landscape content turned 90 degrees. Only the decoded-frame
// (video) fragment shaders call this; OSD/text rendering is left untouched.
static inline float2 rotatedUV(float2 uv, int rotation)
{
    if (rotation == 90)
        return float2(uv.y, 1.0 - uv.x);
    return uv;
}

float4 SampleYUVTexturesRGBA(float2 uv,
                             texture2d<float, access::sample> yTexture,
                             texture2d<float, access::sample> uvTexture)
{
    // Clamped, so linear filtering at the border doesn't pull in the opposite edge.
    constexpr sampler s(address::clamp_to_edge, filter::linear);
    float3 yuv;
    float4 rgba;
    yuv.x = yTexture.sample(s, uv).x;

    yuv.yz = uvTexture.sample(s, uv).xy;
    yuv.x = 1.164383561643836 * (yuv.x - 0.0625);
    yuv.y = yuv.y - 0.5;
    yuv.z = yuv.z - 0.5;

    // BT.709, limited range, as the D3D11 shader and the Vulkan default for untagged video.
    // A BT.2020-to-BT.709 gamut matrix used to follow, applied to gamma-encoded BT.709 video
    // and computed in place (each line read the previous line's result), which
    // oversaturated every video on the Mac (code review M1).
    rgba.x = saturate(yuv.x + 1.792741071428571 * yuv.z);
    rgba.y = saturate(yuv.x - 0.532909328559444 * yuv.z - 0.21324861427373 * yuv.y);
    rgba.z = saturate(yuv.x + 2.112401785714286 * yuv.y);
    rgba.w = 1;
    return rgba;
}

fragment float4 drawDecodedFrameNoBlendingFragment(
    ColorInOut vert [[stage_in]],
    texture2d<float, access::sample> yTexture1 [[texture(0)]],
    texture2d<float, access::sample> uvTexture1 [[texture(1)]],
    constant QuadUniforms& uniforms [[buffer(0)]])
{
    float2 uv = rotatedUV(vert.uv, uniforms.rotation);
    float4 color = SampleYUVTexturesRGBA(uv, yTexture1, uvTexture1);
    color.rgb += uniforms.brightness;
    return color * uniforms.color;
}

struct LinearFrameBlendParameters
{
    float delta;
    float newAlpha;
    float transPct;
};

fragment float4 drawDecodedFrameLinearFrameBlendFragment(
    ColorInOut vert [[stage_in]],
    texture2d<float, access::sample> frame1Y [[texture(2)]],
    texture2d<float, access::sample> frame1UV [[texture(3)]],
    texture2d<float, access::sample> frame2Y [[texture(4)]],
    texture2d<float, access::sample> frame2UV [[texture(5)]],
    constant QuadUniforms& uniforms [[buffer(0)]],
    constant LinearFrameBlendParameters& frameBlend [[buffer(1)]])
{
    float2 uv = rotatedUV(vert.uv, uniforms.rotation);
    float4 frame1RGBA = SampleYUVTexturesRGBA(uv, frame1Y, frame1UV);
    float4 frame2RGBA = SampleYUVTexturesRGBA(uv, frame2Y, frame2UV);
    float4 color = mix(frame1RGBA, frame2RGBA, frameBlend.delta);
    color.a = uniforms.color.a;
    color.rgb += uniforms.brightness;
    return color;
}

struct CubicFrameBlendParameters
{
    float4 weights;
    float newAlpha;
    float transPct;
};

fragment float4 drawDecodedFrameCubicFrameBlendFragment(
    ColorInOut vert [[stage_in]],
    texture2d<float, access::sample> frame1Y [[texture(2)]],
    texture2d<float, access::sample> frame1UV [[texture(3)]],
    texture2d<float, access::sample> frame2Y [[texture(4)]],
    texture2d<float, access::sample> frame2UV [[texture(5)]],
    texture2d<float, access::sample> frame3Y [[texture(6)]],
    texture2d<float, access::sample> frame3UV [[texture(7)]],
    texture2d<float, access::sample> frame4Y [[texture(8)]],
    texture2d<float, access::sample> frame4UV [[texture(9)]],
    constant QuadUniforms& uniforms [[buffer(0)]],
    constant CubicFrameBlendParameters& frameBlend [[buffer(1)]])
{

#if 0
    float4 f1 =
        SampleYUVTexturesRGBA(vert.uv * 2, frame1Y, frame1UV);
    float4 f2 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(1, 0), frame2Y,
                                      frame2UV);
    float4 f3 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(1, 1), frame3Y,
                                      frame3UV);
    float4 f4 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(0, 1), frame4Y,
                                      frame4UV);

    float4 s1 =
        SampleYUVTexturesRGBA(vert.uv * 2, video2frame1Y, video2frame1UV);
    float4 s2 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(1, 0), video2frame2Y,
                                      video2frame2UV);
    float4 s3 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(1, 1), video2frame3Y,
                                      video2frame3UV);
    float4 s4 = SampleYUVTexturesRGBA(vert.uv * 2 - float2(0, 1), video2frame4Y,
                                      video2frame4UV);

    float transPct = frameBlend.transPct;

    //if (transPct > 0)
    //  transPct = 1;

    //transPct = 0;

    if (vert.uv.x < 0.5)
    {
        if (vert.uv.y < 0.5)
        {
            if (vert.uv.x < 0.05)
                return float4(step(vert.uv.y * 2, frameBlend.weights.x), 0, 0, 1);
            return mix(f1, s1, transPct);
        }
        else
        {
            if (vert.uv.x < 0.05)
                return float4(step(vert.uv.y * 2 - 1, frameBlend.weights.w), 0, 0, 1);
            return mix(f4, s4, transPct);
        }
    }
    else
    {
        if (vert.uv.y < 0.5)
        {
            if (vert.uv.x < 0.55)
                return float4(step(vert.uv.y * 2, frameBlend.weights.y), 0, 0, 1);
            return mix(f2, s2, transPct);
        }
        else
        {
            if (vert.uv.x < 0.55)
                return float4(step(vert.uv.y * 2 - 1, frameBlend.weights.z), 0, 0, 1);
            return mix(f3, s3, transPct);
        }
    }
#endif
    //return frameBlend.weights;

    float2 uv = rotatedUV(vert.uv, uniforms.rotation);
    float4 c1 = SampleYUVTexturesRGBA(uv, frame1Y, frame1UV);
    float4 c2 = SampleYUVTexturesRGBA(uv, frame2Y, frame2UV);
    float4 c3 = SampleYUVTexturesRGBA(uv, frame3Y, frame3UV);
    float4 c4 = SampleYUVTexturesRGBA(uv, frame4Y, frame4UV);
    float4 color = (c1 * frameBlend.weights.x) + (c2 * frameBlend.weights.y) +
                   (c3 * frameBlend.weights.z) + (c4 * frameBlend.weights.w);

    color.a = uniforms.color.a;
    color.rgb += uniforms.brightness;
    return color;
}
