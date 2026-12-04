#ifndef _RENDERER_H_
#define _RENDERER_H_

#include <map>
#include <string>

#include "DisplayOutput.h"
#include "Font.h"
#include "Image.h"
#include "Matrix.h"
#include "Shader.h"
#include "SmartPtr.h"
#include "Text.h"
#include "TextureFlat.h"
#include "Vector4.h"
#include "base.h"

#ifdef WIN32
#include <d3d12.h>
#endif

namespace DisplayOutput
{

/*
 */
enum eTextureTargetType
{
    eTexture2D,
    eTexture2DRect
};

/*
 */
enum eStateResetFlags
{
    eEverything = 0xffff,
    eShader = 0x1,
    eDepth = 0x2,
    eBlend = 0x4,
    eRaster = 0x8,
    eTexture = 0x10,
    eSampler = 0x20,
    eMatrices = 0x40,
};

enum eRenderLimits
{
    MAX_TEXUNIT = 29
};

enum eRenderType
{
    eDX9,   // Legacy DirectDraw renderer, since removed
    eDX11,
    eMetal,
};

//	Blending constants
enum eBlendConstant
{
    eZero,
    eOne,
    eSrc_Color,
    eOne_Minus_Src_Color,
    eDst_Color,
    eOne_Minus_Dst_Color,
    eSrc_Alpha,
    eOne_Minus_Src_Alpha,
    eDst_Alpha,
    eOne_Minus_Dst_Alpha,
    eSrc_Alpha_Saturate,
    eBlendConstNone,
};

//	Blendmodes.
enum eBlendMode
{
    eAdd,
    eSub,
    eReverse_Sub,
    eMin,
    eMax,
    eBlendNone,
};

/*
 */
class CBlend
{
  public:
    CBlend(int32_t _src, int32_t _dst, int32_t _mode)
    {
        m_Src = _src;
        m_Dst = _dst;
        m_Mode = _mode;
        m_bEnabled = (_src != eOne || _dst != eZero);
    }
    ~CBlend(){};

    bool m_bEnabled;
    int32_t m_Src;
    int32_t m_Dst;
    int32_t m_Mode;
};

MakeSmartPointers(CBlend);

/*
        CRenderer().

*/
class CRenderer
{
  protected:
    spCTexture m_aspActiveTextures[MAX_TEXUNIT];
    spCTexture m_aspSelectedTextures[MAX_TEXUNIT];
    spCShader m_spActiveShader, m_spSelectedShader;
    spCBlend m_spActiveBlend, m_spSelectedBlend, m_spDefaultBlend;

    std::map<std::string, spCBlend> m_BlendMap;

    spCDisplayOutput m_spDisplay;

    //	Matrices.
    Base::Math::CMatrix4x4 m_WorldMat, m_ViewMat, m_ProjMat;
    uint32_t m_bDirtyMatrices;
    float m_Brightness;
    int m_VideoRotation;  // degrees: 0 = none, 90 = rotate video 90 CW

  public:
    CRenderer();
    virtual ~CRenderer();

    #ifdef WIN32
    /* virtual ComPtr<ID3D12Device> GetDevice() = PureVirtual;
    virtual ComPtr<ID3D12GraphicsCommandList> GetCommandList() = PureVirtual;
    virtual ComPtr<ID3D12CommandQueue> GetCommandQueue() = PureVirtual;
    */
    #endif

    virtual eRenderType Type(void) const = PureVirtual;
    virtual const std::string Description(void) const = PureVirtual;

    //
    virtual bool Initialize(spCDisplayOutput _spDisplay);
    spCDisplayOutput Display() { return m_spDisplay; };

    //
    virtual bool BeginFrame(void) { return (true); };
    virtual bool EndFrame(bool drawn = true) { return (drawn); };
    // Optional external video output (e.g. Syphon on Mac). Call before
    // BeginFrame: only the primary display's renderer is enabled.
    virtual void EnableExternalOutputThisFrame(bool /*enable*/) {}
    // Publish the video pass to external outputs before HUD overlays.
    virtual void CaptureExternalOutputBeforeOverlay() {}
    // Synchronize outstanding GPU work before render-owned resources are released.
    virtual void WaitForIdle() {};

    //	Textures.
    virtual spCTextureFlat
    NewTextureFlat(const uint32_t flags = 0) = PureVirtual;
    virtual spCTextureFlat
    NewTextureFlat(spCImage _spImage, const uint32_t flags = 0) = PureVirtual;

    //	Font.
    virtual spCBaseFont GetFont(CFontDescription& _desc) = PureVirtual;
    virtual spCBaseText NewText(spCBaseFont _font,
                                const std::string& _text) = PureVirtual;
    // Called on the renderer whose display takes over the overlay (startup
    // screen and HUD). Text that lives on a view rather than in the renderer's
    // draw calls moves here.
    virtual void AdoptOverlayText() {}
    virtual void DrawText(spCBaseText _text,
                          const Base::Math::CVector4& _color) = PureVirtual;
    virtual Base::Math::CVector2 GetTextExtent(spCBaseFont /*_spFont*/,
                                               const std::string& /*_text*/)
    {
        return Base::Math::CVector2(0, 0);
    };

    virtual bool HasShaders() { return false; }
    //	Shaders.
    virtual spCShader
    NewShader(const char* _pVertexShader, const char* _pFragmentShader,
              std::vector<std::pair<std::string, eUniformType>> _uniforms =
                  {}) = PureVirtual;

    //	Shortcut helper function.
    void Orthographic();
    void Orthographic(const uint32_t _width, const uint32_t _height);

    //
    enum eMatrixTransformType
    {
        eWorld = 1,
        eView = 2,
        eProjection = 4,
    };

    void SetTransform(const Base::Math::CMatrix4x4& _transform,
                      const eMatrixTransformType _type);

    //	State api.
    virtual void Defaults() = PureVirtual;
    virtual void Reset(const uint32_t _flags);
    virtual void Apply();
    virtual void SetTexture(spCTexture _spTex, const uint32_t _index);
    virtual void SetShader(spCShader _spShader);
    virtual float GetGPUFrameTimeMs() { return -1.0f; }
    virtual float GetGPUUtilization() { return -1.0f; }
    virtual float GetBrightness() const { return m_Brightness; }
    virtual void SetBrightness(float _brightness)
    {
        m_Brightness = _brightness;
    }
    virtual int GetVideoRotation() const { return m_VideoRotation; }
    virtual void SetVideoRotation(int _degrees) { m_VideoRotation = _degrees; }

    virtual eTextureTargetType GetTextureTargetType(void)
    {
        return eTexture2D;
    };

    //
    void AddBlend(std::string _name, int32_t _src, int32_t _dst, int32_t _mode);
    void SetBlend(std::string _blend);

    //	Aux functions.
    virtual void DrawLine(const Base::Math::CVector2& /*_start*/,
                          const Base::Math::CVector2& /*_end*/,
                          const Base::Math::CVector4& /*_color*/,
                          const float /*_width = 1.0f*/){};
    virtual void DrawRect(const Base::Math::CRect& /*_rect*/,
                          const Base::Math::CVector4& /*_color*/,
                          const float /*_width = 1.0f*/){};
    virtual void DrawQuad(const Base::Math::CRect& /*_rect*/,
                          const Base::Math::CVector4& /*_color*/){};
    virtual void DrawQuad(const Base::Math::CRect& /*_rect*/,
                          const Base::Math::CVector4& /*_color*/,
                          const Base::Math::CRect& /*_uvRect*/){};
};

MakeSmartPointers(CRenderer);

} // namespace DisplayOutput

#endif
