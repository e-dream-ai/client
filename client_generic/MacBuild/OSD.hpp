//
//  OSD.hpp
//  e-dream
//
//      Reusable OSD
//
//  Created by Guillaume Louel on 06/03/2024.
//

#ifndef OSD_hpp
#define OSD_hpp

#include <stdio.h>
#include <algorithm>
#include <cmath>
#include <string>

#include "Hud.h"
#include "Log.h"
#include "Rect.h"
#include "fastbez.h"
#include "Settings.h"
#include "Player.h"
#include "PlatformUtils.h"
#include "../Client/StringFormat.h"

namespace Hud {

// Helper to map Perceptual FPS to Speed
inline double PerceptualFPSToSpeed(double fps) {
    return (2 * log(fps)) / log(2) - 1;
}


enum OSDType {
    Speed,
    Brightness,
    Pause,
    Play,
    Previous,
    Next,
    Back10,
    Forward10,
    Like,
    Dislike,
    Report,
    Repeat,
    Shuffle,
    PlayPlaylist
};

class COSD : public CHudEntry {
    
public:
    COSD(Base::Math::CRect rect, double minFps, double maxFps, double minBrightness, double maxBrightness) : CHudEntry(rect), minFps {minFps}, maxFps {maxFps}, minBrightness { minBrightness }, maxBrightness { maxBrightness} {
        
        // initialise currentvalues to mins, this gets updated by the render loop later on
        currentFps = minFps;
        currentBrightness = minBrightness;
        
#ifndef LINUX_GNU
        std::string defaultDir = PlatformUtils::GetWorkingDir();
#else
        std::string defaultDir = std::string("");
#endif
        
        // Grab our background texture
        DisplayOutput::spCImage tmpBg(new DisplayOutput::CImage());
        if (tmpBg->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-bg-700.png"))
        {
            m_spBgTexture = g_Player().Renderer()->NewTextureFlat();
            m_spBgTexture->Upload(tmpBg);
        }

        // Grab our dot classic texture
        DisplayOutput::spCImage tmpDot(new DisplayOutput::CImage());
        if (tmpDot->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-pill.png"))
        {
            m_spDotTexture = g_Player().Renderer()->NewTextureFlat();
            m_spDotTexture->Upload(tmpDot);
        }
        
        // Grab our dot unselected texture
        DisplayOutput::spCImage tmpDotU(new DisplayOutput::CImage());
        if (tmpDotU->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-pill-u.png"))
        {
            m_spDotTexture_u = g_Player().Renderer()->NewTextureFlat();
            m_spDotTexture_u->Upload(tmpDotU);
        }

        // The row of dots as two strips, so any level draws in two quads instead
        // of one per dot (each quad costs a lock and a constant-buffer map).
        DisplayOutput::spCImage stripDot = MakeDotStrip(tmpDot);
        DisplayOutput::spCImage stripDotU = MakeDotStrip(tmpDotU);
        if (stripDot && stripDotU)
        {
            m_spDotStripTexture = g_Player().Renderer()->NewTextureFlat();
            m_spDotStripTexture->Upload(stripDot);
            m_spDotStripTexture_u = g_Player().Renderer()->NewTextureFlat();
            m_spDotStripTexture_u->Upload(stripDotU);
        }
        
        DisplayOutput::spCImage tmpSymbolBrightness(new DisplayOutput::CImage());
        if (tmpSymbolBrightness->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-brightness.png"))
        {
            m_spSymbolBrightnessTexture = g_Player().Renderer()->NewTextureFlat();
            m_spSymbolBrightnessTexture->Upload(tmpSymbolBrightness);
        }

        // Mini hud + symbols (play, pause, back/forward 10s, prev/next, like/dislike
        DisplayOutput::spCImage tmpBgSq(new DisplayOutput::CImage());
        if (tmpBgSq->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-bg-sq.png"))
        {
            m_spBgSqTexture = g_Player().Renderer()->NewTextureFlat();
            m_spBgSqTexture->Upload(tmpBgSq);
        }
        
        DisplayOutput::spCImage tmpPlay(new DisplayOutput::CImage());
        if (tmpPlay->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-play.png"))
        {
            m_spPlayTexture = g_Player().Renderer()->NewTextureFlat();
            m_spPlayTexture->Upload(tmpPlay);
        }

        DisplayOutput::spCImage tmpPause(new DisplayOutput::CImage());
        if (tmpPause->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-pause.png"))
        {
            m_spPauseTexture = g_Player().Renderer()->NewTextureFlat();
            m_spPauseTexture->Upload(tmpPause);
        }

        DisplayOutput::spCImage tmpBack(new DisplayOutput::CImage());
        if (tmpBack->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-back.png"))
        {
            m_spBackTexture = g_Player().Renderer()->NewTextureFlat();
            m_spBackTexture->Upload(tmpBack);
        }
        
        DisplayOutput::spCImage tmpForward(new DisplayOutput::CImage());
        if (tmpForward->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-next.png"))
        {
            m_spForwardTexture = g_Player().Renderer()->NewTextureFlat();
            m_spForwardTexture->Upload(tmpForward);
        }
        
        DisplayOutput::spCImage tmpBack10(new DisplayOutput::CImage());
        if (tmpBack10->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-back10.png"))
        {
            m_spBack10Texture = g_Player().Renderer()->NewTextureFlat();
            m_spBack10Texture->Upload(tmpBack10);
        }
        
        DisplayOutput::spCImage tmpForward10(new DisplayOutput::CImage());
        if (tmpForward10->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-forward10.png"))
        {
            m_spForward10Texture = g_Player().Renderer()->NewTextureFlat();
            m_spForward10Texture->Upload(tmpForward10);
        }

        DisplayOutput::spCImage tmpLike(new DisplayOutput::CImage());
        if (tmpLike->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-like.png"))
        {
            m_spLikeTexture = g_Player().Renderer()->NewTextureFlat();
            m_spLikeTexture->Upload(tmpLike);
        }
        
        DisplayOutput::spCImage tmpDislike(new DisplayOutput::CImage());
        if (tmpDislike->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                           "osd-dislike.png"))
        {
            m_spDislikeTexture = g_Player().Renderer()->NewTextureFlat();
            m_spDislikeTexture->Upload(tmpDislike);
        }
        
        DisplayOutput::spCImage tmpReport(new DisplayOutput::CImage());
        if (tmpReport->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-report.png"))
        {
            m_spReportTexture = g_Player().Renderer()->NewTextureFlat();
            m_spReportTexture->Upload(tmpReport);
        }
        
        DisplayOutput::spCImage tmpRepeat(new DisplayOutput::CImage());
        if (tmpRepeat->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-repeat.png"))
        {
            m_spRepeatTexture = g_Player().Renderer()->NewTextureFlat();
            m_spRepeatTexture->Upload(tmpRepeat);
        }

        DisplayOutput::spCImage tmpPlaylist(new DisplayOutput::CImage());
        if (tmpPlaylist->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-playlist.png"))
        {
            m_spPlaylistTexture = g_Player().Renderer()->NewTextureFlat();
            m_spPlaylistTexture->Upload(tmpPlaylist);
        }

        DisplayOutput::spCImage tmpShuffle(new DisplayOutput::CImage());
        if (tmpShuffle->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-shuffle.png"))
        {
            m_spShuffleTexture = g_Player().Renderer()->NewTextureFlat();
            m_spShuffleTexture->Upload(tmpShuffle);
        }

        // Grab turtle icon (for slower speed indicator)
        DisplayOutput::spCImage tmpTurtle(new DisplayOutput::CImage());
        if (tmpTurtle->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-turtle.png"))
        {
            m_spTurtleTexture = g_Player().Renderer()->NewTextureFlat();
            m_spTurtleTexture->Upload(tmpTurtle);
        }

        // Grab snail icon (for slow zone - double slow indicator)
        DisplayOutput::spCImage tmpSnail(new DisplayOutput::CImage());
        if (tmpSnail->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-snail.png"))
        {
            m_spSnailTexture = g_Player().Renderer()->NewTextureFlat();
            m_spSnailTexture->Upload(tmpSnail);
        }

        // Grab rabbit icon (for faster speed indicator)
        DisplayOutput::spCImage tmpRabbit(new DisplayOutput::CImage());
        if (tmpRabbit->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-rabbit.png"))
        {
            m_spRabbitTexture = g_Player().Renderer()->NewTextureFlat();
            m_spRabbitTexture->Upload(tmpRabbit);
        }

        // Grab bird icon (for fast zone - double fast indicator)
        DisplayOutput::spCImage tmpBird(new DisplayOutput::CImage());
        if (tmpBird->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                               "osd-bird.png"))
        {
            m_spBirdTexture = g_Player().Renderer()->NewTextureFlat();
            m_spBirdTexture->Upload(tmpBird);
        }

        // Set mini BG size
        // Fix A/R
        DisplayOutput::spCDisplayOutput spDisplay = g_Player().Display();
        float aspect = (spDisplay && spDisplay->Width() != 0) ? spDisplay->Aspect() : 1.0f;
        const float s_mini = 0.045f;  // This can be changed to adjust the overall scale of the mini OSD

        m_BgSqCRect = rect;
        m_BgSqCRect.m_X1 *= aspect;

        auto w_bgsq = m_BgSqCRect.Width();
        auto h_bgsq = m_BgSqCRect.Height();
        
        m_BgSqCRect.m_X0 = 0.5f - (w_bgsq * s_mini);
        m_BgSqCRect.m_Y0 = 0.75f - (h_bgsq * s_mini);
        m_BgSqCRect.m_X1 = 0.5f + (w_bgsq * s_mini);
        m_BgSqCRect.m_Y1 = 0.75f + (h_bgsq * s_mini);

        m_LargeSymbolCRect = rect;
        m_LargeSymbolCRect.m_X1 *= aspect;

        auto w_lgs = m_LargeSymbolCRect.Width();
        auto h_lgs = m_LargeSymbolCRect.Height();
        const float s_lgs = s_mini * 135 / 210 ;

        // Position as the first dot (16x45), 30px left, 30px bottom to our main rect (700x210)
        m_LargeSymbolCRect.m_X0 = 0.5f - (w_lgs) * s_lgs;
        m_LargeSymbolCRect.m_Y0 = 0.75f - (h_lgs) * s_lgs;
        m_LargeSymbolCRect.m_X1 = m_LargeSymbolCRect.m_X0 + (2 * w_lgs * s_lgs);
        m_LargeSymbolCRect.m_Y1 = m_LargeSymbolCRect.m_Y0 + (2 * h_lgs * s_lgs);

        
        // Set Background size
        //
        // Compensate screen aspect ratio + aspect ratio of our image 16/9, 700x210
        m_Rect.m_X0 = 0;
        m_Rect.m_X1 = rect.m_X1 * aspect;
        m_Rect.m_Y0 = 0;
        m_Rect.m_Y1 = rect.m_Y1 * 0.3f;

        const float s = 0.15f;  // This can be changed to adjust the overall scale of the OSD
        m_BgCRect = m_Rect;
        m_BgCRect.m_X0 = 0.5f - (m_Rect.Width() * s);
        m_BgCRect.m_Y0 = 0.75f - (m_Rect.Height() * s);
        m_BgCRect.m_X1 = 0.5f + (m_Rect.Width() * s);
        m_BgCRect.m_Y1 = 0.75f + (m_Rect.Height() * s);
        
        
        // Set dot size
        //
        // Compensate screen aspect ratio (image is squared)
        m_DotCRect = rect;
        m_DotCRect.m_X1 *= aspect;
        //m_DotCRect.m_Y1 *= 45 / 16;

        auto w = m_DotCRect.Width();
        auto h = m_DotCRect.Height();

        // Scale our dot relative to our bg (16w vs 700w)
        const float s2_w = s * 16 / 700 ;
        const float s2_h = s * 45 / 700;
        
        // Position as the first dot (16x45), 30px left, 30px bottom to our main rect (700x210)
        m_DotCRect.m_X0 = 0.5 - m_BgCRect.Width() / 2 + m_BgCRect.Width() * 30 / 700;
        m_DotCRect.m_Y0 = 0.75f + m_BgCRect.Height() * 30 / 210;
        m_DotCRect.m_X1 = m_DotCRect.m_X0 + (2 * w * s2_w);
        m_DotCRect.m_Y1 = m_DotCRect.m_Y0 + (2 * h * s2_h);

        // We precalc our gap for the dot drawing, 16 + 8px margin
        dotGap = m_BgCRect.Width() * 24 / 700;
        
        // Set Symbol size
        //
        m_SymbolCRect = rect;
        m_SymbolCRect.m_X1 *= aspect;
        
        w = m_SymbolCRect.Width();
        h = m_SymbolCRect.Height();
        
        // Scale our symbol relative to our bg (65w vs 700w)
        const float s3 = s * 65 / 700 ;

        // Position symbol (65x65) 100px left, 30px top to our main rect (600x210)
        //m_SymbolCRect.m_X0 = 0.5 - m_BgCRect.Width() / 2 + m_BgCRect.Width() / 6;
        // TMP : center the symbol until we fix text
        m_SymbolCRect.m_X0 = 0.5f - (w*s3);
        m_SymbolCRect.m_Y0 = 0.75f - m_BgCRect.Height() * 75 / 210;
        m_SymbolCRect.m_X1 = m_SymbolCRect.m_X0 + (2 * w * s3);
        m_SymbolCRect.m_Y1 = m_SymbolCRect.m_Y0 + (2 * h * s3);

        // Set turtle icon position (top-left corner of OSD background)
        const float iconScale = s * 70 / 700;  // Scale for turtle/rabbit icons (larger)
        m_TurtleCRect = rect;
        m_TurtleCRect.m_X1 *= aspect;
        float iconW = m_TurtleCRect.Width() * iconScale;
        float iconH = m_TurtleCRect.Height() * iconScale;
        
        // Position turtle in top-left corner of OSD bg - closer to dots
        m_TurtleCRect.m_X0 = m_BgCRect.m_X0 + m_BgCRect.Width() * 30 / 700;
        m_TurtleCRect.m_Y0 = m_DotCRect.m_Y0 - iconH * 2 - m_BgCRect.Height() * 30 / 210;
        m_TurtleCRect.m_X1 = m_TurtleCRect.m_X0 + iconW * 2;
        m_TurtleCRect.m_Y1 = m_TurtleCRect.m_Y0 + iconH * 2;
        
        // Set rabbit icon position (top-right corner of OSD background)
        m_RabbitCRect = rect;
        m_RabbitCRect.m_X1 *= aspect;
        
        // Position rabbit in top-right corner of OSD bg - closer to dots
        m_RabbitCRect.m_X1 = m_BgCRect.m_X1 - m_BgCRect.Width() * 30 / 700;
        m_RabbitCRect.m_X0 = m_RabbitCRect.m_X1 - iconW * 2;
        m_RabbitCRect.m_Y0 = m_DotCRect.m_Y0 - iconH * 2 - m_BgCRect.Height() * 30 / 210;
        m_RabbitCRect.m_Y1 = m_RabbitCRect.m_Y0 + iconH * 2;

        // Set second turtle icon position (next to first turtle, for slow zone)
        m_Turtle2CRect = m_TurtleCRect;
        m_Turtle2CRect.m_X0 = m_TurtleCRect.m_X1 + m_BgCRect.Width() * 5 / 700;  // Small gap between icons
        m_Turtle2CRect.m_X1 = m_Turtle2CRect.m_X0 + (m_TurtleCRect.m_X1 - m_TurtleCRect.m_X0);

        // Set second rabbit icon position (next to first rabbit, for fast zone)
        m_Rabbit2CRect = m_RabbitCRect;
        m_Rabbit2CRect.m_X1 = m_RabbitCRect.m_X0 - m_BgCRect.Width() * 5 / 700;  // Small gap between icons
        m_Rabbit2CRect.m_X0 = m_Rabbit2CRect.m_X1 - (m_RabbitCRect.m_X1 - m_RabbitCRect.m_X0);

        // Set FPS text position (centered, where symbol was)
        m_FpsTextRect = m_SymbolCRect;
         
        // Font initialization for FPS display
        m_FontDesc.AntiAliased(true);
        // Scale font size with app size: proportional to OSD bg height in pixels
        DisplayOutput::spCDisplayOutput spDisplayForFont = g_Player().Display();
        const float displayHForFont =
            (spDisplayForFont != nullptr)
                ? static_cast<float>(spDisplayForFont->Height()) / spDisplayForFont->TextScale()
                : 0.0f;
        float fontPx = m_BgCRect.Height() * displayHForFont * 0.3f; // tuned for readability
        m_FontDesc.Height(fontPx);
        m_FontDesc.Style(DisplayOutput::CFontDescription::Normal);
        m_FontDesc.Italic(false);
        m_FontDesc.TypeFace("Lato");
        // All the popup ever writes is a speed like "57.00 fps". Its font size follows
        // the window height, so it's a font of its own; on Windows, drawing the full
        // glyph set for it stalled the first speed keypress by 70-400 ms (client#881).
        m_FontDesc.Glyphs("0123456789. fps");
        // Renderer can be unavailable during early startup; lazily acquire font/text in Render().
        m_spFont = nullptr;
        m_spFpsText = nullptr;
        
        // Large HUD
        tmpBg = NULL;
        tmpDot = NULL;
        tmpDotU = NULL;
        tmpSymbolBrightness = NULL;

        // Mini HUD
        tmpBgSq = NULL;
        tmpPlay = NULL;
        tmpPause = NULL;
        tmpBack = NULL;
        tmpForward = NULL;
        tmpBack10 = NULL;
        tmpForward10 = NULL;
        tmpLike = NULL;
        tmpDislike = NULL;
        tmpReport = NULL;
    };

    using CHudEntry::Visible;

    // Hiding (e.g. HideAll() when credits are toggled) stops Render() from
    // being called, so the FPS text must be disabled here or it stays on screen.
    // Showing is left to Render(), which enables the text only for Speed.
    virtual void Visible(const bool _bState) override
    {
        CHudEntry::Visible(_bState);
        if (!_bState)
        {
            if (m_spFpsText != NULL)
                m_spFpsText->SetEnabled(false);
            ResetFade();
        }
    }

    void ResetFade()
    {
        m_Alpha = 0.f;
        m_LastFadeTime = -1;
        if (m_spFpsText != NULL)
            m_spFpsText->SetEnabled(false);
    }

    // Popups fade in quickly and fade out more slowly (client#782). The
    // HudManager duration is how long the popup stays fully up; the fade-out
    // runs after it, so the entry lives kFadeOut longer. A popup re-shown while
    // it's still on screen (e.g. repeated A/D) keeps its current alpha instead
    // of fading in again.
    static constexpr double kFadeIn = kHudFadeIn;
    static constexpr double kFadeOut = kHudFadeOut;

    bool Render(const double _time, DisplayOutput::spCRenderer _spRenderer)
    {
        const double elapsed = _time - m_StartTime;
        const bool holding = m_Duration <= 0.0 || elapsed < m_Duration;
        if (!holding && (m_Alpha <= 0.f || elapsed >= m_Duration + kFadeOut))
        {
            // Faded out: let the HudManager drop the entry.
            ResetFade();
            return false;
        }
        const double dt = m_LastFadeTime < 0 ? 0 : std::max(0.0, _time - m_LastFadeTime);
        m_LastFadeTime = _time;
        if (holding)
            m_Alpha = std::min(1.f, m_Alpha + static_cast<float>(dt / kFadeIn));
        else
            m_Alpha = std::max(0.f, m_Alpha - static_cast<float>(dt / kFadeOut));
        // The first frame after a pop draws at a small alpha instead of nothing.
        if (holding && m_Alpha <= 0.f)
            m_Alpha = 0.01f;
        const Base::Math::CVector4 tint(1, 1, 1, m_Alpha);

        if (m_spBgTexture == NULL)
            return false;

        // The font and text are made where the speed is drawn, below, at the size the
        // window has by then. Making them here too, at the size worked out in the
        // constructor, built a second font whenever the two sizes differed.

        DisplayOutput::spCRenderer spRenderer = _spRenderer;

        if (type == Speed || type == Brightness) {
            // Setup & Draw background
            spRenderer->Reset(DisplayOutput::eTexture | DisplayOutput::eShader);
            spRenderer->SetTexture(m_spBgTexture, 0);
            spRenderer->SetBlend("alphablend");
            spRenderer->SetShader(NULL);
            spRenderer->Apply();

            spRenderer->DrawQuad(m_BgCRect, tint, m_spBgTexture->GetRect());
            
            // Setup & Draw symbol/text based on type
            if (type == Speed) {
                // Calculate scaled value to determine which zone we're in
                double scaledValueForIcons = (PerceptualFPSToSpeed(currentFps - 0.01) - minFps) * 27 / (maxFps - minFps);
                bool isFastZone = scaledValueForIcons > 27;  // Red zone
                bool isSlowZone = scaledValueForIcons < 0.8; // Blue zone
                
                // Set common state once (blend and shader already set from background draw)
                if (isFastZone) {
                    // Fast zone: One rabbit on left, one bird on right
                    if (m_spRabbitTexture != NULL) {
                        spRenderer->SetTexture(m_spRabbitTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_TurtleCRect, tint, m_spRabbitTexture->GetRect());
                    }
                    if (m_spBirdTexture != NULL) {
                        spRenderer->SetTexture(m_spBirdTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_RabbitCRect, tint, m_spBirdTexture->GetRect());
                    }
                } else if (isSlowZone) {
                    // Slow zone: One snail on left, one turtle on right
                    if (m_spSnailTexture != NULL) {
                        spRenderer->SetTexture(m_spSnailTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_TurtleCRect, tint, m_spSnailTexture->GetRect());
                    }
                    if (m_spTurtleTexture != NULL) {
                        spRenderer->SetTexture(m_spTurtleTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_RabbitCRect, tint, m_spTurtleTexture->GetRect());
                    }
                } else {
                    // Normal zone: One turtle on left, one rabbit on right
                    if (m_spTurtleTexture != NULL) {
                        spRenderer->SetTexture(m_spTurtleTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_TurtleCRect, tint, m_spTurtleTexture->GetRect());
                    }
                    
                    if (m_spRabbitTexture != NULL) {
                        spRenderer->SetTexture(m_spRabbitTexture, 0);
                        spRenderer->Apply();
                        spRenderer->DrawQuad(m_RabbitCRect, tint, m_spRabbitTexture->GetRect());
                    }
                }
                
                // Draw FPS numeric display (horizontally centered, above the indicator dots)
                // Update font only if display size changes (avoid reallocating every frame)
                DisplayOutput::spCDisplayOutput spDisplayForFps = g_Player().Display();
                int displayWInt = spDisplayForFps ? static_cast<int>(spDisplayForFps->Width()) : 0;
                int displayHInt = spDisplayForFps ? static_cast<int>(spDisplayForFps->Height()) : 0;
                float displayW = (float)displayWInt;
                float displayH = (float)displayHInt;
                float fontPx = m_BgCRect.Height() * displayH * 0.3f;
                if (spDisplayForFps) {
                    fontPx /= spDisplayForFps->TextScale();
                }

                bool fontChanged = false;
                if (fontPx > 0.0f &&
                    (m_LastFontPx <= 0.0f || std::fabs(m_LastFontPx - fontPx) > 0.5f)) {
                    m_LastFontPx = fontPx;
                    m_FontDesc.Height(fontPx);
                    m_spFont = spRenderer->GetFont(m_FontDesc);
                    if (m_spFont != NULL) {
                        m_spFpsText = spRenderer->NewText(m_spFont, "");
                    } else {
                        m_spFpsText = NULL;
                    }
                    fontChanged = true;
                    m_LastFpsText.clear();
                }

                bool displayChanged = (displayWInt != m_LastDisplayWidth ||
                                       displayHInt != m_LastDisplayHeight);
                if (displayChanged) {
                    m_LastDisplayWidth = displayWInt;
                    m_LastDisplayHeight = displayHInt;
                }

                if (m_spFpsText != NULL && displayW > 0.0f && displayH > 0.0f) {
                    std::string fpsText = string_format("%.2f fps", currentFps);
                    bool textChanged = (fpsText != m_LastFpsText);
                    if (textChanged || fontChanged || displayChanged) {
                        m_LastFpsText = fpsText;
                        m_spFpsText->SetText(fpsText);

                        Base::Math::CVector2 extent = m_spFpsText->GetExtent();
                        float textW = extent.m_X;
                        float textH = extent.m_Y;

                        float textY = m_SymbolCRect.m_Y0 + (m_SymbolCRect.Height() - textH) * 0.5f;
                        float textX = 0.5f - (textW * 0.5f) + (m_BgCRect.Width() * 0.04f);

                        m_spFpsText->SetRect(Base::Math::CRect(textX, textY, textX + textW, textY + textH));
                    }
                    m_spFpsText->SetEnabled(true);
                    Base::Math::CVector4 textColor = TextColor();
                    textColor.m_W *= m_Alpha;
                    spRenderer->DrawText(m_spFpsText, textColor);
                }
            } else {
                // Brightness - use original symbol, hide FPS text
                if (m_spFpsText != NULL) {
                    m_spFpsText->SetEnabled(false);
                }
                // Blend and shader already set from background draw
                if (m_spSymbolBrightnessTexture != NULL) {
                    spRenderer->SetTexture(m_spSymbolBrightnessTexture, 0);
                    spRenderer->Apply();
                    spRenderer->DrawQuad(m_SymbolCRect, tint, m_spSymbolBrightnessTexture->GetRect());
                }
            }
            
            // Setup & Draw dots (batched to minimize Apply() calls)

            // Scale back linearly min-max to 0-27
            double scaledValue = 0;
            
            if (type == Speed) {
                // We cheat a bit to align our rough fps to dots
                scaledValue = (PerceptualFPSToSpeed(currentFps - 0.01) - minFps) * 27 / (maxFps - minFps);
            } else {
                scaledValue = (currentBrightness - minBrightness) * 27 / (maxBrightness - minBrightness);
            }

            bool isFastZone = scaledValue > 27;
            bool isSlowZone = scaledValue < 0.8;

            // How many dots are lit: those with index below the value (the dot
            // row wraps in the fast and slow zones).
            const double litBelow = isFastZone ? scaledValue - kDots
                                  : isSlowZone ? scaledValue + kDots
                                               : scaledValue;
            const int litCount = litBelow <= 0 ? 0
                               : std::min(kDots, static_cast<int>(std::ceil(litBelow)));

            spRenderer->SetBlend("alphablend");
            spRenderer->SetShader(NULL);

            if (m_spDotStripTexture != NULL && m_spDotStripTexture_u != NULL) {
                // Two quads: the lit strip cropped to the first litCount cells,
                // the unlit strip to the rest. Each dot sits centred in its cell.
                const float x0 = m_DotCRect.m_X0 -
                    dotGap * (kDotCellPx - kDotWidthPx) / (2.f * kDotCellPx);
                const float split = x0 + litCount * dotGap;
                const float u = static_cast<float>(litCount) / kDots;
                if (litCount > 0) {
                    spRenderer->SetTexture(m_spDotStripTexture, 0);
                    spRenderer->Apply();
                    spRenderer->DrawQuad(
                        Base::Math::CRect(x0, m_DotCRect.m_Y0, split, m_DotCRect.m_Y1),
                        tint, Base::Math::CRect(0.f, 0.f, u, 1.f));
                }
                if (litCount < kDots) {
                    spRenderer->SetTexture(m_spDotStripTexture_u, 0);
                    spRenderer->Apply();
                    spRenderer->DrawQuad(
                        Base::Math::CRect(split, m_DotCRect.m_Y0,
                                          x0 + kDots * dotGap, m_DotCRect.m_Y1),
                        tint, Base::Math::CRect(u, 0.f, 1.f, 1.f));
                }
            } else {
                // Strips unavailable: one quad per dot.
                for (int i = 0; i < kDots; i++) {
                    const DisplayOutput::spCTextureFlat& dot = i < litCount ? m_spDotTexture : m_spDotTexture_u;
                    if (dot == NULL)
                        continue;
                    spRenderer->SetTexture(dot, 0);
                    spRenderer->Apply();
                    spRenderer->DrawQuad(
                        Base::Math::CRect(m_DotCRect.m_X0 + i * dotGap, m_DotCRect.m_Y0,
                                          m_DotCRect.m_X1 + i * dotGap, m_DotCRect.m_Y1),
                        tint, dot->GetRect());
                }
            }
        } else {
            // Show mini hud!
            // Hide FPS text for mini hud types
            if (m_spFpsText != NULL) {
                m_spFpsText->SetEnabled(false);
            }
            
            // Setup & Draw background. Without its image (a missing or refused file), the
            // symbol below is drawn alone.
            spRenderer->Reset(DisplayOutput::eTexture | DisplayOutput::eShader);
            spRenderer->SetBlend("alphablend");
            spRenderer->SetShader(NULL);
            if (m_spBgSqTexture != NULL) {
                spRenderer->SetTexture(m_spBgSqTexture, 0);
                spRenderer->Apply();
                spRenderer->DrawQuad(m_BgSqCRect, tint, m_spBgSqTexture->GetRect());
            }
            
            // Setup & Draw symbol (blend and shader already set from background)
            DisplayOutput::spCTextureFlat symbolTexture;
            switch (type) {
                case Pause:
                    symbolTexture = m_spPauseTexture;
                    break;
                case Play:
                    symbolTexture = m_spPlayTexture;
                    break;
                case Previous:
                    symbolTexture = m_spBackTexture;
                    break;
                case Next:
                    symbolTexture = m_spForwardTexture;
                    break;
                case Back10:
                    symbolTexture = m_spBack10Texture;
                    break;
                case Forward10:
                    symbolTexture = m_spForward10Texture;
                    break;
                case Like:
                    symbolTexture = m_spLikeTexture;
                    break;
                case Dislike:
                    symbolTexture = m_spDislikeTexture;
                    break;
                case Report:
                    symbolTexture = m_spReportTexture;
                    break;
                case Repeat:
                    symbolTexture = m_spRepeatTexture;
                    break;
                case Shuffle:
                    symbolTexture = m_spShuffleTexture;
                    break;
                case PlayPlaylist:
                    symbolTexture = m_spPlaylistTexture;
                    break;
                default:
                    symbolTexture = m_spPauseTexture;
                    break;
            }

            if (symbolTexture != NULL) {
                spRenderer->SetTexture(symbolTexture, 0);
                spRenderer->Apply();
                spRenderer->DrawQuad(m_LargeSymbolCRect, tint, symbolTexture->GetRect());
            }
        }
        
        
        // Draw FPS counter
        /*
         // @TODO : check why text ALWAYS appear bottom left and never disappear
         
        DisplayOutput::spCDisplayOutput spDisplayForLegacyFps = g_Player().Display();
        const uint32_t displayH = spDisplayForLegacyFps ? spDisplayForLegacyFps->Height() : 0;
        m_FontDesc.Height(72 * displayH / 2000);
        m_spFont = g_Player().Renderer()->GetFont(m_FontDesc);

        m_spText = g_Player().Renderer()->NewText(m_spFont, string_format(" %.2f FPS", currentValue));
        m_spText->SetEnabled(true);

        float edge = 12 / (float)_spRenderer->Display()->Width();

        std::map<std::string, CStat*>::const_iterator i;

        //    Figure out text extent for all strings.
        Base::Math::CRect extent;
        Base::Math::CVector2 size = m_spText->GetExtent();
        extent = extent.Union(Base::Math::CRect(0, 0, size.m_X + (edge * 2),
                                                size.m_Y + (edge * 2)));

        //    Draw quad.
        spRenderer->Reset(DisplayOutput::eTexture | DisplayOutput::eShader);

        Base::Math::CRect r(
            0.5f - (extent.Width() * 0.5f), extent.m_Y0 ,
            0.5f + (extent.Width() * 0.5f), extent.m_Y1 );

        spRenderer->SetBlend("alphablend");
        spRenderer->SetShader(NULL);
        spRenderer->Apply();

        spRenderer->DrawQuad(r, Base::Math::CVector4(1, 0.855f, 0.722f, 1));
        
         */
        return true;
    }

    void SetFPS(double value) { currentFps = value; }
    void SetBrightness(double value) { currentBrightness = value; }
    void SetType(OSDType value) { type = value; }
private:
    // Values we are displaying
    double minFps, maxFps, currentFps;
    double minBrightness, maxBrightness, currentBrightness;

    OSDType type;

    // Textures and coordinates for main hud (large 700px)
    DisplayOutput::spCTextureFlat m_spBgTexture, m_spDotTexture, m_spDotTexture_u, m_spSymbolBrightnessTexture;
    DisplayOutput::spCTextureFlat m_spDotStripTexture, m_spDotStripTexture_u;  // all 27 dots, see MakeDotStrip

    // The dot row: kDots dots, each kDotCellPx wide in osd-bg-700.png's pixels
    // (a 16 px dot and an 8 px gap; see dotGap).
    static constexpr int kDots = 27;
    static constexpr int kDotWidthPx = 16;
    static constexpr int kDotCellPx = 24;

    // kDots copies of a dot image side by side, each centred in its cell, so a
    // strip cropped at a cell boundary cuts through transparent gap only.
    static DisplayOutput::spCImage MakeDotStrip(const DisplayOutput::spCImage& _dot)
    {
        if (!_dot || !_dot->GetFormat().is(DisplayOutput::eImage_RGBA8) ||
            _dot->GetWidth() == 0)
            return nullptr;
        const uint32_t w = _dot->GetWidth();
        const uint32_t h = _dot->GetHeight();
        const uint32_t cell = w * kDotCellPx / kDotWidthPx;
        const uint32_t offset = (cell - w) / 2;
        DisplayOutput::spCImage strip(new DisplayOutput::CImage());
        strip->Create(cell * kDots, h, DisplayOutput::eImage_RGBA8);
        uint8_t* dst = strip->GetData(0);
        const uint8_t* src = _dot->GetData(0);
        if (!dst || !src)
            return nullptr;
        const uint32_t dstPitch = strip->GetPitch(0);
        const uint32_t srcPitch = _dot->GetPitch(0);
        std::fill(dst, dst + static_cast<size_t>(dstPitch) * h, uint8_t(0));
        for (int i = 0; i < kDots; i++)
            for (uint32_t y = 0; y < h; y++)
                std::copy(src + y * srcPitch, src + y * srcPitch + w * 4,
                          dst + y * dstPitch + (i * cell + offset) * 4);
        return strip;
    }
    Base::Math::CRect m_BgCRect, m_DotCRect, m_SymbolCRect;
    
    // Textures and coordinates for mini hud (210sq)
    DisplayOutput::spCTextureFlat m_spBgSqTexture, m_spPlayTexture, m_spPauseTexture, m_spBackTexture, m_spForwardTexture, m_spBack10Texture, m_spForward10Texture, m_spLikeTexture, m_spDislikeTexture, m_spReportTexture, m_spRepeatTexture, m_spShuffleTexture, m_spPlaylistTexture;

    Base::Math::CRect m_BgSqCRect, m_LargeSymbolCRect;

    
    // Turtle, Snail, Rabbit and Bird icons for speed OSD
    DisplayOutput::spCTextureFlat m_spTurtleTexture, m_spSnailTexture, m_spRabbitTexture, m_spBirdTexture;
    Base::Math::CRect m_TurtleCRect, m_RabbitCRect;
    Base::Math::CRect m_Turtle2CRect, m_Rabbit2CRect;  // Second icons for fast/slow zones
    
    // FPS Counter text
    DisplayOutput::CFontDescription m_FontDesc;
    DisplayOutput::spCBaseFont m_spFont;
    DisplayOutput::spCBaseText m_spFpsText;
    Base::Math::CRect m_FpsTextRect;
    float m_LastFontPx = 0.0f;
    int m_LastDisplayWidth = 0;
    int m_LastDisplayHeight = 0;
    std::string m_LastFpsText;  // Track last displayed value to avoid unnecessary updates
    
    // Precalculations for rendering
    float dotGap;

    float m_Alpha = 0.f;          // current fade level
    double m_LastFadeTime = -1;   // _time of the last Render, for the fade step
};

// @TODO : clean those old pointers at some point
MakeSmartPointers(COSD);

// Lower-right moon shown while playback is stalled waiting for video data
// (client#732). Draws one frame of osd-buffering.png, a sprite sheet that
// osd-icons/make_osd_icons.py renders as kFrames phases (new -> full -> new) in a
// kCols-wide grid; keep the two in step.
//
// It stays in the HudManager for the life of the app. The client calls
// SetStalled() every frame, and Render() owns all the timing. Stalls often come
// in bursts (buffer, play a few frames, buffer again), so gaps shorter than
// kClearHold count as part of one stall. Nothing shows until the stall has
// lasted kShowDelay seconds (so a lone hiccup doesn't flash it; client#823),
// then it fades in, and fades out once there has been no stall for kClearHold
// seconds. The phase runs
// off the clock and never restarts, so the moon keeps going round.
class CBufferingIndicator : public CHudEntry
{
  public:
    static constexpr int kFrames = 24;
    static constexpr int kCols = 6;
    static constexpr int kRows = (kFrames + kCols - 1) / kCols;
    static constexpr double kCycleSeconds = 2.4;  // one new -> full -> new
    static constexpr double kShowDelay = 0.5;
    static constexpr double kClearHold = 1.0;
    static constexpr double kFadeIn = 0.25;
    static constexpr double kFadeOut = 0.4;

    // _fontHeight is the HUD console font size: the moon is sized and inset to
    // sit on the bottom text row of the lower-right indicators.
    explicit CBufferingIndicator(uint32_t _fontHeight)
        : CHudEntry(Base::Math::CRect(1, 1)), m_FontHeight(_fontHeight)
    {
#ifndef LINUX_GNU
        std::string defaultDir = PlatformUtils::GetWorkingDir();
#else
        std::string defaultDir = std::string("");
#endif
        DisplayOutput::spCImage img(new DisplayOutput::CImage());
        if (img->Load(g_Settings()->Get("settings.app.InstallDir", defaultDir) +
                          "osd-buffering.png"))
        {
            m_spTexture = g_Player().Renderer()->NewTextureFlat();
            m_spTexture->Upload(img);
        }
    }

    // Call every frame. _stalled: playback is stuck waiting for video.
    // _awaiting: a command asked for new content that hasn't started to
    // appear yet (client#474); unlike a stall it has no clear hold, so the moon
    // fades out as the new dream fades in. Also re-shows the entry, since
    // HudManager::Toggle() hides every entry when an overlay is toggled.
    void SetStalled(bool _stalled, bool _awaiting = false)
    {
        m_Stalled = _stalled;
        m_Awaiting = _awaiting;
        Visible(true);
    }

    bool Render(const double _time, DisplayOutput::spCRenderer _spRenderer) override
    {
        if (!CHudEntry::Render(_time, _spRenderer))
            return false;

        const bool holding = m_LastStalledTime >= 0 && _time - m_LastStalledTime < kClearHold;
        if (m_Stalled)
            m_LastStalledTime = _time;
        const bool waiting = m_Stalled || m_Awaiting;
        const bool active = waiting || holding;
        if (active && !m_WasActive)
            m_ActiveStart = _time;
        m_WasActive = active;
        if (waiting)
            m_LastWaitingTime = _time;

        // The hold bridges gaps between bursts and keeps the moon up while it
        // fades, but it doesn't count toward kShowDelay. Only time spent
        // actually waiting does, so a one-frame stall can't show the moon.
        const bool wasShowing = m_Showing;
        if (!active)
            m_Showing = false;
        else if (m_LastWaitingTime - m_ActiveStart >= kShowDelay)
            m_Showing = true;
        // The mock server's throttle_test.py checks for these.
        if (m_Showing != wasShowing)
            g_Log->Info("Buffering moon %s", m_Showing ? "shown" : "hidden");

        const double dt = m_LastTime < 0 ? 0 : std::max(0.0, _time - m_LastTime);
        m_LastTime = _time;
        if (m_Showing)
        {
            m_Alpha = std::min(1.f, m_Alpha + static_cast<float>(dt / kFadeIn));
        }
        else
        {
            m_Alpha = std::max(0.f, m_Alpha - static_cast<float>(dt / kFadeOut));
        }

        if (m_Alpha <= 0.f || !m_spTexture || !_spRenderer)
            return true;
        auto spDisplay = _spRenderer->Display();
        if (!spDisplay || spDisplay->Width() == 0 || spDisplay->Height() == 0)
            return true;

        // Same metrics as CStatsConsole, so the moon lines up with the right
        // edge and bottom row of the indicator text above it.
        const float screenW = static_cast<float>(spDisplay->Width());
        const float screenH = static_cast<float>(spDisplay->Height());
        const float px = m_FontHeight * screenH / 1080.f * 1.2f;
        const float edge = m_FontHeight * screenH / 1080.f / screenW;
        Base::Math::CRect rect(1.f - edge - px / screenW, 1.f - edge - px / screenH,
                               1.f - edge, 1.f - edge);

        const int frame =
            static_cast<int>(std::fmod(_time, kCycleSeconds) / kCycleSeconds * kFrames) % kFrames;
        const float u = static_cast<float>(frame % kCols) / kCols;
        const float v = static_cast<float>(frame / kCols) / kRows;
        Base::Math::CRect uv(u, v, u + 1.f / kCols, v + 1.f / kRows);

        _spRenderer->Reset(DisplayOutput::eTexture | DisplayOutput::eShader);
        _spRenderer->SetTexture(m_spTexture, 0);
        _spRenderer->SetBlend("alphablend");
        _spRenderer->SetShader(NULL);
        _spRenderer->Apply();
        _spRenderer->DrawQuad(rect, Base::Math::CVector4(1, 1, 1, m_Alpha), uv);
        return true;
    }

  private:
    DisplayOutput::spCTextureFlat m_spTexture;
    uint32_t m_FontHeight;
    bool m_Stalled = false;
    bool m_Awaiting = false;
    bool m_WasActive = false;
    bool m_Showing = false;
    double m_ActiveStart = 0;
    double m_LastStalledTime = -1;
    double m_LastWaitingTime = 0;
    double m_LastTime = -1;
    float m_Alpha = 0.f;
};

MakeSmartPointers(CBufferingIndicator);

}

#endif /* OSD_hpp */
