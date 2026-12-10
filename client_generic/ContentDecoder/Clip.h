//
//  Clip.h
//  e-dream
//
//  Created by Tibi Hencz on 5.1.2024.
//

#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <boost/atomic.hpp>

#include "SmartPtr.h"
#include "FrameDisplay.h"
#include "ContentDecoder.h"
#include "CacheManager.h"

namespace ContentDecoder
{


class CClip
{
    using spCTextureFlat = DisplayOutput::spCTextureFlat;
    using spCRenderer = DisplayOutput::spCRenderer;

  public:
    enum eClipFlags
    {
        None = 0,
        Discarded = 1,
        ReverseHistory = 2
    };

    enum class BufferingState {
        NotBuffering,  // Normal playback
        Buffering,     // Initial buffering before playback starts
        Rebuffering    // Paused playback to rebuild buffer
    };

    
  private:
    struct DecoderClock
    {
        double clock;
        double acc;
        double interframeDelta;
        bool started;
    };

public: // tmp public for debug
    sClipMetadata m_ClipMetadata;
    DecoderClock m_DecoderClock{};
private: //tmp
    // m_spRenderer must be declared before m_spFrameDisplay so that the frame
    // display (and its CTextureFlatVulkan) is destroyed BEFORE the renderer
    // ref count drops. C++ destructs members in reverse declaration order.
    spCRenderer m_spRenderer;
    spCFrameDisplay m_spFrameDisplay;
    spCContentDecoder m_spDecoder;
    ContentDecoder::spCVideoFrame m_spFrameData;
    DisplayOutput::spCImage m_spImageRef;
public: // tmp public for debug
    sFrameMetadata m_CurrentFrameMetadata;
private: // tmp
    mutable std::shared_mutex m_CurrentFrameMetadataLock;
    double m_StartTime = 0.0;
    double m_EndTime = 0.0;
    boost::atomic<bool> m_HasFinished;
    boost::atomic<bool> m_IsFadingOut;
public:
    float m_FadeInSeconds = 5.f;
    float m_FadeOutSeconds = 5.f;
    float m_Alpha = 0.f;
    float m_LastCalculatedAlpha = 0.0f;  // Store last calculated alpha (needed for pause/buffering and transition completion)
private:
    eClipFlags m_ClipFlags = eClipFlags::None;

    // We need these to handle resumes
    double m_ResumeStartTime = 0.0;
    bool m_IsResume = false;
    
    bool m_IsPreloaded = false;
 
    // Buffering-related fields
    BufferingState m_BufferingState = BufferingState::NotBuffering;
    double m_RequestedStartTime = 0.0;  // When clip was requested to start
    double m_ActualStartTime = 0.0;     // When clip actually started playing
    double m_RebufferingStartTime = 0.0; // When rebuffering began
    double m_TotalBufferingTime = 0.0;   // Accumulated buffering time
    bool m_HasStartedPlaying = false;    // Whether playback has actually begun

    
  private:
    /// Un-finishes a clip that a fade's deadline stopped while it still had frames.
    void ResumeIfStoppedEarly(double _currentTimelineTime);
    /// Returns the number of frames to advance (0 = no new frame needed, 1+ = frames to skip)
    int GetFramesToAdvance(double _timelineTime, DecoderClock* _decoderClock) const;
    ///    Grab a frame from the decoder and use it as a texture.
    bool GrabVideoFrame();
    /// Discard frames from the queue without processing them (for catching up)
    void DiscardFrames(int count);
    spCVideoFrame m_LastValidFrame;  // Store the last successfully decoded frame
    uint32_t m_FramesDiscarded = 0;
    uint32_t m_FramesShort = 0;
    uint32_t m_RebufferCount = 0;

    // Adaptive playback speed for streaming clips (client#770): when the link
    // can't keep up, play slower instead of stopping to rebuffer. 1.0 = the
    // requested speed; it never goes above that. Internal only: the requested
    // speed is what the server and the overlays see.
    struct AdaptiveSpeed
    {
        double lastSampleTime = -1;   // timeline time of the last sample
        int64_t lastBytes = -1;       // bytes downloaded at that sample
        double rateFast = 0;          // smoothed link rate, bytes/s, short half-life
        double rateSlow = 0;          // same, long half-life
        bool haveRate = false;
        double lastLoggedSpeed = 1.0;
    };
    AdaptiveSpeed m_Adapt;
    double m_PlaybackSpeed = 1.0;
    void UpdatePlaybackSpeed(double _timelineTime);
    uint32_t RebufferResumeFrames() const;

public:
    double GetPlaybackSpeed() const { return m_PlaybackSpeed; }

    CClip(const sClipMetadata& _metadata, spCRenderer _spRenderer,
          int32_t _displayMode, uint32_t _displayWidth,
          uint32_t _displayHeight);
    bool Start(int64_t _seekFrame = -1);
    void Stop();
    // Must be called by the render/update thread before asynchronous teardown.
    void ReleaseRenderResources();
    
    // Starts the decoder filling its queue. By default the file is opened on the
    // decoder thread, not the caller's (client#804): a failed open then shows up
    // in IsPreloadFailed(), not in the return value.
    bool Preload(int64_t _seekFrame = -1, bool _asyncOpen = true);
    bool IsPreloadComplete() const;
    bool IsPreloadFailed() const
    {
        return m_spDecoder && m_spDecoder->FailedToOpen();
    }

    bool StartPlayback(int64_t _seekFrame = -1);
    
    bool Update(double _timelineTime, bool isPaused = false);
    bool DrawFrame(spCRenderer _spRenderer, float alpha = -1.0f);
    void SetDisplaySize(uint32_t _displayWidth, uint32_t _displayHeight);

    spCContentDecoder GetDecoder() const { return m_spDecoder; }

    const sClipMetadata& GetClipMetadata() const { return m_ClipMetadata; }
    void SetClipMetadata(const sClipMetadata& _metadata)
    {
        m_ClipMetadata = _metadata;
    }
    /// Gets the frame index of the last frame read from the encoder. Thread safe function.
    uint32_t GetCurrentFrameIdx() const;
    const sFrameMetadata& GetCurrentFrameMetadata() const;
    /// A copy of the current frame's metadata, taken under its lock. Use this from other
    /// threads: GrabVideoFrame overwrites the struct GetCurrentFrameMetadata refers to.
    sFrameMetadata CopyCurrentFrameMetadata() const;
    uint32_t GetFrameCount() const;
    void SetStartTime(double _startTime);
    double GetStartTime() const { return m_StartTime; }
    double GetLength() const
    {
        return GetFrameCount() / m_ClipMetadata.decodeFps;
    }
    double GetLength(float _atFps) const { return GetFrameCount() / _atFps; }
    bool HasFinished() const { return m_HasFinished.load(); }
    void ResetFinished() {
        m_HasFinished.exchange(false);
    }
    bool IsFadingOut() const { return m_IsFadingOut.load(); }

    void SetTransitionLength(float _fadeInSeconds, float _fadeOutSeconds)
    {
        m_FadeInSeconds = _fadeInSeconds;
        m_FadeOutSeconds = _fadeOutSeconds;
    }
    // Fade-in and fade-out must together leave ~3s in the middle of the clip,
    // the time the player needs to preload the next one (it cannot do so
    // during a transition). Leaves the value alone while the length is unknown.
    float ClampFadeToLength(float _seconds) const;
    std::tuple<float, float> GetTransitionLength() const
    {
        return {m_FadeInSeconds, m_FadeOutSeconds};
    }
    void FadeOut(double _currentTimelineTime);
    // Undoes FadeOut() when the crossfade from this clip stops without replacing it
    // (a new command cancelled it): the clip ends with its frames again, and if the
    // fade's deadline had already stopped it, it plays on from the frame it shows.
    void CancelFadeOut(double _currentTimelineTime);
    // Moves the end later, never earlier: the player keeps the outgoing clip of a
    // crossfade playing until the crossfade itself ends (#1070).
    void EndNoSoonerThan(double _endTime) { m_EndTime = std::max(m_EndTime, _endTime); }
    double GetEndTime() const { return m_EndTime; }
    void SetFlags(eClipFlags _flags) { m_ClipFlags = _flags; }
    eClipFlags GetFlags() const { return m_ClipFlags; }
    void SkipTime(float _secondsForward);
    void SetFps(double _fps) { m_ClipMetadata.decodeFps = _fps; }
    // Update decode fps AND recompute m_EndTime from remaining frames at the
    // new rate, anchored at _currentTimelineTime. Leaves m_EndTime alone while
    // the clip is already fading out (FadeOut has pinned a hard stop there).
    void UpdatePlaybackRate(double _newFps, double _currentTimelineTime);
    
    void SetResumeTime(double startTime) {
        m_ResumeStartTime = startTime;
        m_IsResume = true;
    }
    bool IsNearEnd() const;

    bool IsBuffering() const { return m_BufferingState != BufferingState::NotBuffering; }
    bool IsRebuffering() const { return m_BufferingState == BufferingState::Rebuffering; }
    /// Frames thrown away to catch up with the timeline.
    uint32_t GetFramesDiscarded() const { return m_FramesDiscarded; }
    /// Frames the timeline had passed that weren't in the queue to discard.
    uint32_t GetFramesShort() const { return m_FramesShort; }
    uint32_t GetRebufferCount() const { return m_RebufferCount; }
    double GetActualStartTime() const { return m_ActualStartTime; }
    double GetTotalBufferingTime() const { return m_TotalBufferingTime; }
    bool HasStartedPlaying() const { return m_HasStartedPlaying; }
    
    // Get the FrameDisplay for seamless transition frame inheritance
    spCFrameDisplay GetFrameDisplay() const { return m_spFrameDisplay; }
   
};
MakeSmartPointers(CClip);
} // namespace ContentDecoder
