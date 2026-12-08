#ifndef _RENDERERMETAL_H_
#define _RENDERERMETAL_H_

#include <map>
#include <string>
#include <atomic>
#include <chrono>
#include <shared_mutex>

#include "Font.h"
#include "Image.h"
#include "Renderer.h"
#include "SmartPtr.h"
#include "TextureFlatMetal.h"
#include "base.h"
#include <CoreFoundation/CFBase.h>

namespace DisplayOutput
{

class CRendererMetal : public CRenderer
{
    spCTextureFlat m_spSoftCorner;
    spCImage m_spTextImage;
    spCTextureFlat m_spTextTexture;
    Base::Math::CRect m_textRect;
    CFTypeRef m_pRendererContext;
    std::shared_mutex m_textureMutex;
    std::map<std::string, spCBaseFont> m_fontPool;
    // Read by command buffer completion handlers on Metal's threads (#873).
    // Never freed: a late handler may still read it after this renderer is gone.
    std::atomic<bool>* m_pIsAlive;
    bool m_externalOutputThisFrame = false;  // primary display, set per frame
    bool m_syphonCaptureThisFrame = false;   // a Syphon client is receiving
    // Test screenshots: with INFINIDREAM_TEST_SCREENSHOT_DIR set, about once a second the
    // presented frame is copied out and written there as <unix time>.ppm, for the
    // mock-server tests. App only, not the screensaver.
    std::string m_screenshotDir;
    std::chrono::steady_clock::time_point m_nextScreenshot{};
#ifdef __OBJC__
    bool
    CreateMetalTextureFromDecoderFrame(CVPixelBufferRef pixelBuffer,
                                       CVMetalTextureRef* _pMetalTextureRef,
                                       uint32_t plane);
    bool GetYUVMetalTextures(spCTextureFlatMetal _texture,
                             CVMetalTextureRef* _outYTexture,
                             CVMetalTextureRef* _outUVTexture);
#endif

  public:
    CRendererMetal();
    virtual ~CRendererMetal();

    virtual eRenderType Type(void) const { return eMetal; };
    virtual const std::string Description(void) const { return "Metal"; }
    bool Initialize(spCDisplayOutput _spDisplay);
    void Defaults();
    bool BeginFrame(void);
    bool EndFrame(bool drawn = true);
    void CaptureExternalOutputBeforeOverlay() override;
    void Apply();
    void Reset(const uint32_t _flags);
    spCTextureFlat NewTextureFlat(const uint32_t flags = 0);
    spCTextureFlat NewTextureFlat(spCImage _spImage, const uint32_t flags = 0);
    spCBaseFont GetFont(CFontDescription& _desc);
    spCBaseText NewText(spCBaseFont _font, const std::string& _text);
    void AdoptOverlayText() override;
    void DrawText(spCBaseText _text, const Base::Math::CVector4& _color);
    Base::Math::CVector2 GetTextExtent(spCBaseFont _spFont,
                                       const std::string& _text);
    spCShader
    NewShader(const char* _pVertexShader, const char* _pFragmentShader,
              std::vector<std::pair<std::string, eUniformType>> uniforms = {});
    void Clear();
    void DrawQuad(const Base::Math::CRect& _rect,
                  const Base::Math::CVector4& _color);
    void DrawQuad(const Base::Math::CRect& _rect,
                  const Base::Math::CVector4& _color,
                  const Base::Math::CRect& _uvRect);
    float GetGPUFrameTimeMs();
    float GetGPUUtilization();
    void EnableExternalOutputThisFrame(bool enable) override
    {
        m_externalOutputThisFrame = enable;
    }

};

MakeSmartPointers(CRendererMetal);

} // namespace DisplayOutput

#endif
