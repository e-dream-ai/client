//
//  Clip.cpp
//  e-dream
//
//  Created by Tibi Hencz on 5.1.2024.
//

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <numeric>

#include "Clip.h"
#include "StepTimer.h"
#include "CubicFrameDisplay.h"
#include "LinearFrameDisplay.h"

#ifdef WIN32
#include "../DisplayOutput/D3D11/RendererDX11.h"
#elif defined(LINUX_GNU)
#include "../DisplayOutput/Vulkan/RendererVulkan.h"
#endif

namespace ContentDecoder
{

CClip::CClip(const sClipMetadata& _metadata, spCRenderer _spRenderer,
             int32_t _displayMode, uint32_t _displayWidth,
             uint32_t _displayHeight)
    : m_ClipMetadata(_metadata), m_spRenderer(_spRenderer),
m_CurrentFrameMetadata{}, m_HasFinished(false), m_IsFadingOut(false)
{
    //    Create frame display.
    if (_displayMode == 2)
    {
        g_Log->Info("Using piecewise cubic video display...");
        m_spFrameDisplay = std::make_shared<CCubicFrameDisplay>(m_spRenderer);
    }
    else if (_displayMode == 1)
    {
        g_Log->Info("Using piecewise linear video display...");
        m_spFrameDisplay = std::make_shared<CLinearFrameDisplay>(m_spRenderer);
        g_Settings()->Set("settings.player.DisplayMode", 1);
    }

    if (m_spFrameDisplay && !m_spFrameDisplay->Valid())
    {
        g_Log->Warning("FrameDisplay failed, falling back to normal");
        g_Settings()->Set("settings.player.DisplayMode", 0);
        m_spFrameDisplay = nullptr;
    }

    //    Fallback to normal.
    if (m_spFrameDisplay == nullptr)
    {
        g_Log->Info("Using normal video display...");
        m_spFrameDisplay = std::make_shared<CFrameDisplay>(m_spRenderer);
        g_Settings()->Set("settings.player.DisplayMode", 0);
    }

    m_spFrameDisplay->SetDisplaySize(_displayWidth, _displayHeight);

#ifndef LINUX_GNU
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    AVPixelFormat pf = AV_PIX_FMT_RGBA;
#else
    AVPixelFormat pf = AV_PIX_FMT_RGB32;
#endif

    // On PowerPC machines we need to use different pixel format!
#if defined(MAC) && defined(__BIG_ENDIAN__)
    pf = AV_PIX_FMT_BGR32_1;
#endif

#else

    AVPixelFormat pf = AV_PIX_FMT_RGBA;
#if defined(__BIG_ENDIAN__)
    pf = AV_PIX_FMT_RGBA;  // RGBA is byte-order agnostic for our purposes
#endif

#endif
    m_spDecoder = std::make_shared<CContentDecoder>(
        (uint32_t)abs(g_Settings()->Get("settings.player.BufferLength", 25)),
        pf);
    m_spImageRef = std::make_shared<DisplayOutput::CImage>();

#ifdef WIN32
    // Pass the renderer's ID3D11Device to the decoder so FFmpeg D3D11VA
    // shares the same device and decoded frames can be sampled GPU-natively.
    if (m_spRenderer)
    {
        auto* rendererDX11 = dynamic_cast<DisplayOutput::CRendererDX11*>(m_spRenderer.get());
        if (rendererDX11)
            m_spDecoder->SetD3D11Device(rendererDX11->GetDevice());
        else
            g_Log->Warning("CClip: renderer is not CRendererDX11; hw decode will be unavailable");
    }
#elif defined(LINUX_GNU)
    // Decode on the renderer's GPU via Vulkan Video when it supports it, and
    // leave YUV frames for the renderer to convert when it can.
    if (m_spRenderer)
    {
        auto* rendererVulkan = dynamic_cast<DisplayOutput::CRendererVulkan*>(m_spRenderer.get());
        if (rendererVulkan)
            m_spDecoder->SetVulkanOutput(rendererVulkan->GetVideoDecodeDeviceName(),
                                         rendererVulkan->HasYUVConversion());
        else
            g_Log->Warning("CClip: renderer is not CRendererVulkan; hw decode will be unavailable");
    }
#endif
}

bool CClip::Start(int64_t _seekFrame)
{
/*    m_DecoderClock = {};
    return m_spDecoder->Start(m_ClipMetadata, _seekFrame);*/
    
    // Reset buffering state and timing values
    m_BufferingState = BufferingState::Buffering;
    m_RequestedStartTime = m_StartTime;
    m_ActualStartTime = 0.0;
    m_TotalBufferingTime = 0.0;
    m_HasStartedPlaying = false;
    
    g_Log->Info("Starting clip %s in buffering mode (seek: %d), waiting for frames...",
                m_ClipMetadata.dreamData.uuid.c_str(), _seekFrame);

    // First preload the clip. Open the file before returning, so a missing or
    // corrupt one fails here.
    if (!Preload(_seekFrame, false)) {
        return false;
    }
    
    // Then start playback
    //return StartPlayback(_seekFrame);
    
    // Just initialize the decoder and start filling the frame queue
    return m_spDecoder->Start(m_ClipMetadata, _seekFrame);
}

void CClip::Stop() { m_spDecoder->Stop(); }

void CClip::ReleaseRenderResources()
{
    Base::CStepTimer totalTimer("clip ReleaseRenderResources total");
    if (m_spRenderer)
    {
        Base::CStepTimer timer("clip ReleaseRenderResources WaitForIdle");
        m_spRenderer->WaitForIdle();
    }

    // Vulkan textures and command buffers are owned by the frame display. Release
    // them while serialized with rendering; decoder teardown may then happen on a
    // worker without touching the renderer or its command pool.
    m_spFrameDisplay.reset();
    m_spFrameData.reset();
    m_LastValidFrame.reset();
    m_spImageRef.reset();
    m_spRenderer.reset();
}

bool CClip::Preload(int64_t _seekFrame, bool _asyncOpen)
{
    g_Log->Info("Starting preloading %s at frame %d", m_ClipMetadata.path.c_str(), _seekFrame);
    g_Log->Info("Dream: %s by %s", m_ClipMetadata.dreamData.name.c_str(), m_ClipMetadata.dreamData.artist.c_str());
 
    // Reset flags
    m_HasFinished.exchange(false);
    m_IsFadingOut.exchange(false);
    m_IsPreloaded = false;
    
    // Initialize the decoder without starting playback
    if (!m_spDecoder->Start(m_ClipMetadata, _seekFrame, _asyncOpen)) {
        g_Log->Error("Failed to initialize decoder for %s", m_ClipMetadata.path.c_str());
        return false;
    }
    
    m_IsPreloaded = true;
    return true;
}

bool CClip::IsPreloadComplete() const {
    if (!m_IsPreloaded || !m_spDecoder) {
        return false;
    }
    
    // Require a minimum number of frames to consider preloading complete
    uint32_t queueLength = m_spDecoder->QueueLength();
    uint32_t minFramesRequired = 5;  // Match the Rebuffering exit threshold in Update()
    
    bool complete = queueLength >= minFramesRequired;
    
    /*if (complete && (queueLength < 25)) {
        g_Log->Info("Clip %s preload complete with %d frames",
                  m_ClipMetadata.dreamData.uuid.c_str(), queueLength);
    }*/
    
    return complete;
}

bool CClip::StartPlayback(int64_t _seekFrame)
{
    if (!m_IsPreloaded) {
        g_Log->Error("Cannot start playback - clip not preloaded");
        return false;
    }
    
    m_DecoderClock = {};
    m_DecoderClock.started = false;

/*    // Initialize clock to actual start time to avoid frame skipping
    m_DecoderClock.clock = m_ActualStartTime;
    m_DecoderClock.started = true;  // Mark as started so first frame doesn't skip timing*/
    m_DecoderClock.acc = 0.0;
    m_DecoderClock.interframeDelta = 0.0;
    g_Log->Info("Start playback is reseting decoder clock");
    m_HasStartedPlaying = true;

    return true;
    //return m_spDecoder->Start(m_ClipMetadata, _seekFrame);
}



//    Calculate how many frames we need to advance based on elapsed time
//    Returns: 0 = no new frame needed, 1+ = number of frames to advance
// Adaptive playback speed (client#770). "Adaptive media playout": the speed
// is the rate the link can sustain (feedforward), corrected by how much video
// is buffered ahead (feedback), so a slow link plays slower instead of
// stopping and starting.
//
//   R  link rate, bytes/s: two smoothed rates of download progress, the lower
//      of the two, so drops are felt fast and recoveries trusted slowly
//   C  bytes/s this dream needs at the requested speed: bytes per frame
//      (file size / frames) * decode fps
//   B  seconds of video buffered ahead at the requested speed: downloaded
//      bytes the decoder hasn't read, plus the decoded frame queue
//
//   target = clamp((R / C) * (1 + kGain * (B - kTargetBuffer) / kTargetBuffer),
//                  kMinSpeed, 1)
//
// The speed moves toward the target at limited rates, faster down than up.
// Below kMinSpeed the existing rebuffer pause takes over when the queue runs
// dry. Cached clips and finished downloads play at the requested speed.
namespace
{
constexpr double kSampleInterval = 0.25;   // s between samples
constexpr double kRateHalfLifeFast = 2.0;  // s
constexpr double kRateHalfLifeSlow = 8.0;  // s
constexpr double kTargetBuffer = 4.0;      // s of video ahead
constexpr double kGain = 0.5;
constexpr double kMinSpeed = 0.10;
constexpr double kSlewDown = 0.5;          // speed units per second
constexpr double kSlewUp = 0.1;
}

void CClip::UpdatePlaybackSpeed(double _timelineTime)
{
    ContentDecoder::CContentDecoder::StreamStats stats;
    const auto& dream = m_ClipMetadata.dreamData;
    const double fps = m_ClipMetadata.decodeFps;
    const bool streaming = m_spDecoder && m_spDecoder->GetStreamStats(stats);
    if (!streaming || stats.finished || dream.size <= 0 || dream.frames <= 0 || fps <= 0)
    {
        if (m_PlaybackSpeed != 1.0)
            g_Log->Info("Adaptive speed: back to 1.00x for %s (%s)", dream.uuid.c_str(),
                        streaming && stats.finished ? "download finished" : "not streaming");
        m_PlaybackSpeed = 1.0;
        m_Adapt.lastLoggedSpeed = 1.0;
        return;
    }

    if (m_Adapt.lastSampleTime >= 0 && _timelineTime - m_Adapt.lastSampleTime < kSampleInterval)
        return;
    const double dt = m_Adapt.lastSampleTime < 0 ? 0 : _timelineTime - m_Adapt.lastSampleTime;
    if (dt > 2.0)
    {
        // A long gap (pause, rebuffer, timeline jump): start the rate over.
        m_Adapt.lastSampleTime = _timelineTime;
        m_Adapt.lastBytes = stats.bytesDownloaded;
        return;
    }

    if (dt > 0 && m_Adapt.lastBytes >= 0)
    {
        const double inst = static_cast<double>(stats.bytesDownloaded - m_Adapt.lastBytes) / dt;
        const double aFast = 1.0 - std::exp(-dt * std::log(2.0) / kRateHalfLifeFast);
        const double aSlow = 1.0 - std::exp(-dt * std::log(2.0) / kRateHalfLifeSlow);
        if (!m_Adapt.haveRate)
        {
            m_Adapt.rateFast = m_Adapt.rateSlow = inst;
            m_Adapt.haveRate = true;
        }
        else
        {
            m_Adapt.rateFast += aFast * (inst - m_Adapt.rateFast);
            m_Adapt.rateSlow += aSlow * (inst - m_Adapt.rateSlow);
        }
    }
    m_Adapt.lastSampleTime = _timelineTime;
    m_Adapt.lastBytes = stats.bytesDownloaded;

    const double bytesPerFrame = static_cast<double>(dream.size) / dream.frames;
    const double needed = bytesPerFrame * fps;  // C
    const double bufferAhead =
        (static_cast<double>(stats.bytesAhead) / bytesPerFrame + m_spDecoder->QueueLength()) / fps;  // B
    // Before the first rate sample, steer by the buffer alone.
    const double sustainable = m_Adapt.haveRate
                                   ? std::min(m_Adapt.rateFast, m_Adapt.rateSlow) / needed
                                   : 1.0;  // R / C
    double target = sustainable * (1.0 + kGain * (bufferAhead - kTargetBuffer) / kTargetBuffer);
    target = std::clamp(target, kMinSpeed, 1.0);

    if (target < m_PlaybackSpeed)
        m_PlaybackSpeed = std::max(target, m_PlaybackSpeed - kSlewDown * dt);
    else
        m_PlaybackSpeed = std::min(target, m_PlaybackSpeed + kSlewUp * dt);

    if (std::fabs(m_PlaybackSpeed - m_Adapt.lastLoggedSpeed) >= 0.1 ||
        (m_PlaybackSpeed >= 1.0 && m_Adapt.lastLoggedSpeed < 1.0))
    {
        g_Log->Info("Adaptive speed: %.2fx for %s (link %.0f KB/s, needs %.0f KB/s, %.1f s ahead, target %.2fx)",
                    m_PlaybackSpeed, dream.uuid.c_str(),
                    std::min(m_Adapt.rateFast, m_Adapt.rateSlow) / 1024.0, needed / 1024.0,
                    bufferAhead, target);
        m_Adapt.lastLoggedSpeed = m_PlaybackSpeed;
    }
}

// Resume from a rebuffer once about a second of frames is decoded, not just a
// handful, so a starved link doesn't cycle on/off every few frames (client#770).
// Never more than the decoder queues before it pauses: above about 21 fps a second
// of frames didn't fit, and the clip stayed rebuffering forever on a black screen.
uint32_t CClip::RebufferResumeFrames() const
{
    const uint32_t oneSecond = static_cast<uint32_t>(std::ceil(m_ClipMetadata.decodeFps));
    const uint32_t ceiling = m_spDecoder ? m_spDecoder->QueueHighWater() : 21;
    return std::clamp<uint32_t>(oneSecond, std::min<uint32_t>(5, ceiling), ceiling);
}

int CClip::GetFramesToAdvance(double _timelineTime,
                              DecoderClock* _decoderClock) const
{
    double deltaTime = _timelineTime - _decoderClock->clock;
    
    // Detect large time gaps (like clip transitions) and reset timing
    if (deltaTime > 1.0 && _decoderClock->started) {
        g_Log->Info("Large time gap detected (%.6f seconds), resetting decoder clock", deltaTime);
        _decoderClock->started = false;
        _decoderClock->acc = 0.0;
        deltaTime = 0.0;
    }
    
    _decoderClock->clock = _timelineTime;
    if (!_decoderClock->started)
    {
        _decoderClock->started = true;
        _decoderClock->acc = 0.0;  // Initialize accumulator
        g_Log->Info("First frame timing - reinit acc and force grab");
        return 1;  // Need first frame
    }
    _decoderClock->acc += deltaTime * m_PlaybackSpeed;

    const double dt = 1.0 / m_ClipMetadata.decodeFps;
    
    // Calculate how many complete frame intervals have passed
    int framesToAdvance = static_cast<int>(_decoderClock->acc / dt);
    
    // Keep only the fractional remainder
    _decoderClock->acc = std::fmod(_decoderClock->acc, dt);

    // This is our inter-frame delta, > 0 < 1
    _decoderClock->interframeDelta = _decoderClock->acc / dt;

    if (framesToAdvance > 1) {
        g_Log->Debug("Frame timing catch-up: advancing %d frames (deltaTime: %.4f, dt: %.4f)",
                     framesToAdvance, deltaTime, dt);
    }

    return framesToAdvance;
}

void CClip::DiscardFrames(int count)
{
    for (int i = 0; i < count; ++i) {
        spCVideoFrame frame = m_spDecoder->PopVideoFrame();
        if (!frame) {
            // No more frames in queue, stop discarding
            g_Log->Info("DiscardFrames: only discarded %d of %d requested (queue empty)", i, count);
            break;
        }
        ++m_FramesDiscarded;
        // Frame is automatically released when shared_ptr goes out of scope
    }
}

bool CClip::Update(double _timelineTime, bool isPaused)
{
    m_Alpha = m_LastCalculatedAlpha;
    
    // Check buffering state
    if (m_BufferingState != BufferingState::NotBuffering) {
        uint32_t queueLength = m_spDecoder->QueueLength();
        bool decoderEnded = m_spDecoder->DecoderThreadEnded();  // Check if decoder thread finished, not if all frames consumed
        
        // Check if we have enough frames to start/resume playback
        // OR if the decoder has ended (meaning no more frames will arrive)
        if (m_BufferingState == BufferingState::Buffering && (queueLength >= 10 || (decoderEnded && queueLength > 0))) {
            // Initial buffer filled, start playback
            if (decoderEnded && queueLength < 10) {
                g_Log->Info("Decoder ended with only %d frames (less than target 10), starting playback anyway for %s",
                            queueLength, m_ClipMetadata.dreamData.uuid.c_str());
            } else {
                g_Log->Info("Initial buffer filled (%d frames), starting playback for %s",
                            queueLength, m_ClipMetadata.dreamData.uuid.c_str());
            }
            m_BufferingState = BufferingState::NotBuffering;
            
            // Set the actual start time when playback begins
            if (!m_HasStartedPlaying) {
                m_ActualStartTime = _timelineTime;
                m_HasStartedPlaying = true;
                
                // Update the clip's timeline position
                SetStartTime(m_ActualStartTime);
                
                // Start actual playback
                // Not the decoder's m_SeekTargetFrame: its thread resets that
                // without a lock (#873), and StartPlayback doesn't use it.
                StartPlayback();
            }
        }
        else if (m_BufferingState == BufferingState::Rebuffering &&
                 (queueLength >= RebufferResumeFrames() || (decoderEnded && queueLength > 0))) {
            // Rebuffer filled, resume playback
            if (decoderEnded && queueLength < RebufferResumeFrames()) {
                g_Log->Info("Decoder ended with only %d frames (less than target %u), resuming playback anyway for %s",
                            queueLength, RebufferResumeFrames(), m_ClipMetadata.dreamData.uuid.c_str());
            } else {
                g_Log->Info("Buffer refilled (%d frames), resuming playback for %s",
                            queueLength, m_ClipMetadata.dreamData.uuid.c_str());
            }
            
            // Track how long we were buffering
            double bufferingDuration = _timelineTime - m_RebufferingStartTime;
            m_TotalBufferingTime += bufferingDuration;
            
            m_BufferingState = BufferingState::NotBuffering;
        }
        else if (decoderEnded && queueLength == 0) {
            // Decoder ended and no frames available - clip is finished. Logged once:
            // this runs every frame until the player moves on.
            if (!m_HasFinished.exchange(true))
                g_Log->Info("Decoder ended with no frames available for %s, marking as finished",
                            m_ClipMetadata.dreamData.uuid.c_str());
            return false;
        }
        else {
            // Still buffering, don't update the frame
            return true;    // Return true so player knows we're still active
        }
    }
    
    // Check if we need to rebuffer (unless we're near the end or decoder has ended)
    bool nearEnd = IsNearEnd();
    bool decoderEnded = m_spDecoder->DecoderThreadEnded();
    
    // Only check for rebuffering if decoder is still running
    // If decoder has ended, we just play whatever frames we have left
    if (!decoderEnded && m_spDecoder->QueueLength() < 2) {
        // Log state for debugging
        /*g_Log->Info("Buffer low check: nearEnd=%d, queue=%d, for %s",
                  nearEnd ? 1 : 0,
                  m_spDecoder->QueueLength(), m_ClipMetadata.dreamData.uuid.c_str());
        */
        // During transitions, we're more conservative about what we consider "near end"
        if (!nearEnd) {
            g_Log->Info("Buffer too low (%d frames), entering rebuffering state for %s",
                      m_spDecoder->QueueLength(), m_ClipMetadata.dreamData.uuid.c_str());
            m_BufferingState = BufferingState::Rebuffering;
            m_RebufferingStartTime = _timelineTime;
            ++m_RebufferCount;
            return true;
        }
    }

    if (_timelineTime < m_StartTime) {
        return false;
    }

    // A clip that ran out keeps drawing its last picture while a crossfade goes on from
    // it (#890). Stop its clock: advancing it slid the cubic blend toward a frame that
    // never comes, then snapped back once a frame period, a 20 Hz stutter (#936).
    if (m_HasFinished.load())
        return false;

    if (!isPaused)
        UpdatePlaybackSpeed(_timelineTime);

    int framesToAdvance = GetFramesToAdvance(_timelineTime, &m_DecoderClock);
    
    if (framesToAdvance > 0)
    {
        // A few frames per tick is normal whenever the video plays faster than the
        // display refreshes (32 fps on a 29.97 Hz display advances 2 frames about twice
        // a second). Feed each of those through the frame display, so the cubic/linear
        // blend keeps consecutive frames; discarding one shows as a hitch. Only a real
        // catch-up (after a stall) discards, and only beyond the blend window.
        constexpr int kMaxFramesFedPerTick = 4;
        const int framesToFeed = std::min(framesToAdvance, kMaxFramesFedPerTick);
        if (framesToAdvance > framesToFeed) {
            int framesToDiscard = framesToAdvance - framesToFeed;

            // Don't discard more frames than we have in the queue
            uint32_t queueLength = m_spDecoder->QueueLength();
            if (framesToDiscard >= static_cast<int>(queueLength)) {
                // We're very far behind - discard all but one frame
                const int available = std::max(0, static_cast<int>(queueLength) - 1);
                m_FramesShort += static_cast<uint32_t>(framesToDiscard - available);
                framesToDiscard = available;
            }

            if (framesToDiscard > 0) {
                DiscardFrames(framesToDiscard);
            }
        }

        // The earlier frames of this tick; always leave one for the grab below.
        for (int i = 1; i < framesToFeed && m_spDecoder->QueueLength() > 1; ++i)
            GrabVideoFrame();

        // Now grab the actual frame we want to display
        if (!GrabVideoFrame())
        {
            // Check if we're at the last frame and should mark as finished
            if (m_CurrentFrameMetadata.maxFrameIdx > 0 &&
                m_CurrentFrameMetadata.frameIdx >= m_CurrentFrameMetadata.maxFrameIdx)
            {
                g_Log->Info("marking dream %s as finished at frame %u/%u",
                            m_ClipMetadata.dreamData.uuid.c_str(), m_CurrentFrameMetadata.frameIdx,
                            m_CurrentFrameMetadata.maxFrameIdx);

                // No frame came, so the frame display didn't shift, but the clock above
                // wrapped the blend back to the start of a frame. Hold it at the end, the
                // picture drawn just before, so the held frame doesn't step back (#936).
                m_DecoderClock.interframeDelta = 1.0;

                if (m_FadeOutSeconds == 0.f)
                    m_Alpha = 1.f;
                
                m_HasFinished.exchange(true);
                m_IsFadingOut.exchange(false);
                
                return false;
            }
            // If we're near the end, don't fail as we used to (this may no longer be needed)
            else if (m_LastValidFrame && IsNearEnd())
            {
                g_Log->Info("Reusing last valid, faking increment count");
                // Just keep using the last valid frame
                m_spFrameData = m_LastValidFrame;
                std::unique_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
                m_CurrentFrameMetadata.frameIdx++;
            }
            else
            {
                return false;
            }
        }
    }
    
    // temporarily needed by basic per frame renderer at startup, we should avoid this path in the future
    // Cubic/linear don't need this
    if (m_spFrameData == nullptr)
        return false;

    // Triple check that we have a frame to display. Seems like an issue on WIN32 somehow ?
    if (m_spFrameData == nullptr)
	{
        g_Log->Error("GrabVideoFrame() returned true but no frame data available?");
		return false;
	}

    uint32_t idx = m_spFrameData->GetMetaData().frameIdx;
    uint32_t maxIdx = m_spFrameData->GetMetaData().maxFrameIdx;
    double delta = m_DecoderClock.interframeDelta / m_ClipMetadata.decodeFps;
    
    // Calculate secondsIn based on timeline for resume cases
    double secondsIn;
    if (m_IsResume) {
        secondsIn = _timelineTime - m_ResumeStartTime;
    } else {
        // We no longer take into account StartAtFrame from FrameDisplay
        secondsIn = idx / m_ClipMetadata.decodeFps + delta;
    }
    
    // Calculate remaining time based on actual video frames
    // This is more accurate than using m_EndTime which may have been set
    // before the decoder knew the correct frame count
    double secondsOut = (maxIdx - idx) / m_ClipMetadata.decodeFps - delta;
    secondsOut = std::fmin(secondsOut, (m_EndTime - _timelineTime));

    const float fadeInSeconds = ClampFadeToLength(m_FadeInSeconds);
    const float fadeOutSeconds = ClampFadeToLength(m_FadeOutSeconds);

    if (fadeOutSeconds > 0 && secondsOut > 0 && secondsOut < fadeOutSeconds) {
        if (!m_IsFadingOut.load()) {
            g_Log->Info("Fade out started for %s: %.1f seconds remaining, idx=%u/%u",
                        m_ClipMetadata.dreamData.uuid.c_str(), secondsOut, idx, maxIdx);
        }
        m_IsFadingOut.exchange(true);
    }

    if (isPaused) {
        // If we're paused, use the last calculated alpha value
        m_Alpha = m_LastCalculatedAlpha;
        return true;
    }
    
    if (fadeOutSeconds > 0)
    {
        float fadeInFactor = (float)std::fmin(secondsIn / fadeInSeconds, 1.f);
        float fadeOutFactor = (float)std::fmin(secondsOut / fadeOutSeconds, 1.f);
        float alpha = fadeInFactor * fadeOutFactor;

        if (secondsOut <= 0)
        {
            if (!m_HasFinished.exchange(true))
                g_Log->Info("marking dream %s as finished at frame %u/%u",
                            m_ClipMetadata.dreamData.uuid.c_str(), idx, maxIdx);
            return false;
        }
        m_Alpha = alpha;
        m_LastCalculatedAlpha = m_Alpha;  // Store for pause state
    } else {
        m_Alpha = 1.f;
        m_LastCalculatedAlpha = m_Alpha;  // Store for pause state
    }

    return true;
}

bool CClip::DrawFrame(spCRenderer _spRenderer, float alpha) {
    // Use passed alpha if valid (>= 0), otherwise fall back to internal m_Alpha
    float effectiveAlpha = (alpha >= 0.0f) ? alpha : m_Alpha;
    
    if (m_BufferingState == BufferingState::Buffering) {
        // Could display a loading indicator here
        //g_Log->Info("Buffering, nothing to display yet (ql: %d)", m_spDecoder->QueueLength());
        return false; // Nothing to draw yet
    }
    
    // If we're buffering, draw the last valid frame again
    if (IsBuffering()) {
        if (m_LastValidFrame) {
            // Use the last valid frame while buffering
            m_spFrameData = m_LastValidFrame;
            return m_spFrameDisplay->Draw(_spRenderer, effectiveAlpha, m_DecoderClock.interframeDelta);
        }
        return false; // No frame yet
    }
    
    if (!m_spFrameData)
        return false;
    return m_spFrameDisplay->Draw(_spRenderer, effectiveAlpha, m_DecoderClock.interframeDelta);
}

void CClip::SetDisplaySize(uint32_t _displayWidth, uint32_t _displayHeight)
{
    m_spFrameDisplay->SetDisplaySize(_displayWidth, _displayHeight);
}

bool CClip::GrabVideoFrame()
{
    /*g_Log->Info("GrabVideoFrame() - Attempting to pop frame from queue (size: %d)",
                m_spDecoder->QueueLength());
    */
    spCVideoFrame frame = m_spDecoder->PopVideoFrame();
    if (!frame) {
        g_Log->Info("GrabVideoFrame() - No frame available, returning false");
        return false;
    }
    
    if (frame)
    {
        m_spFrameData = frame;

        // Store this as our last valid frame
        m_LastValidFrame = frame;
        
        {
            std::unique_lock<std::shared_mutex> lock(
                m_CurrentFrameMetadataLock);
            m_CurrentFrameMetadata = m_spFrameData->GetMetaData();
            
            /*g_Log->Info("GrabVideoFrame() - Successfully grabbed frame %d",
                        m_CurrentFrameMetadata.frameIdx);*/
        }
        // GPU-resident hw frames and YUV frames awaiting GPU conversion are
        // handed to the texture as AVFrames; everything else is CPU RGBA.
        const bool bindFrame =
            m_spFrameData->IsHWFrame() || m_spFrameData->IsYUVFrame();

        // CPU-path: keep a sized CImage ref for Upload(). Not needed for bound frames.
        if (!bindFrame)
        {
            if (m_spImageRef->GetWidth() != m_spFrameData->Width() ||
                m_spImageRef->GetHeight() != m_spFrameData->Height())
            {
                m_spImageRef->Create(m_spFrameData->Width(),
                                     m_spFrameData->Height(),
                                     DisplayOutput::eImage_RGBA8, false, true);
            }
        }

        spCTextureFlat& currentTexture =
            m_spFrameDisplay->RequestTargetTexture();
        if (!currentTexture)
            currentTexture = m_spRenderer->NewTextureFlat();

        if (!currentTexture)
            return false;
        if (m_spFrameData->Frame())
        {
            if (bindFrame)
            {
                // GPU-backed frame (D3D11VA / VideoToolbox): bind directly —
                // no sws_scale, no CPU→GPU upload. YUV frames (Vulkan): upload
                // the planes and convert on the GPU.
                if (!currentTexture->BindFrame(m_spFrameData))
                {
                    // BindFrame can fail for unsupported surface formats (e.g. P010).
                    // Log once and drop this frame; the next frame may succeed or
                    // the decoder will fall back to software on the next file open.
                    static bool s_bindFrameFailLogged = false;
                    if (!s_bindFrameFailLogged)
                    {
                        g_Log->Warning("CClip: BindFrame failed; dropping frame "
                                       "(unsupported surface format?)");
                        s_bindFrameFailLogged = true;
                    }
                }
            }
            else
            {
                // Software frame: copy pixel buffer and upload to GPU texture.
                m_spImageRef->SetStorageBuffer(m_spFrameData->StorageBuffer());
                currentTexture->Upload(m_spImageRef);
            }
        }
    }

    return true;
}

float CClip::ClampFadeToLength(float _seconds) const
{
    const auto* info = m_spDecoder ? m_spDecoder->GetVideoInfo() : nullptr;
    if (!info || info->m_TotalFrameCount == 0 || m_ClipMetadata.decodeFps <= 0.0)
        return _seconds;
    constexpr double kPreloadSeconds = 3.0;
    // Clips too short for that get a near-cut rather than 0, which would
    // never signal the fade-out that starts the transition.
    constexpr double kMinFadeSeconds = 0.05;
    const double length = info->m_TotalFrameCount / m_ClipMetadata.decodeFps;
    const double maxFade = std::fmax((length - kPreloadSeconds) / 2.0, kMinFadeSeconds);
    return (float)std::fmin(_seconds, maxFade);
}

bool CClip::IsNearEnd() const
{
    if (!m_CurrentFrameMetadata.maxFrameIdx) return false;
    
    uint32_t framesRemaining = m_CurrentFrameMetadata.maxFrameIdx - m_CurrentFrameMetadata.frameIdx;
    return framesRemaining < 50; // We might adjust that, good start point. might need push to 25+
}

uint32_t CClip::GetCurrentFrameIdx() const
{
    std::shared_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
    return m_CurrentFrameMetadata.frameIdx;
}

sFrameMetadata CClip::CopyCurrentFrameMetadata() const
{
    std::shared_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
    return m_CurrentFrameMetadata;
}

const sFrameMetadata& CClip::GetCurrentFrameMetadata() const
{
    std::shared_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
    return m_CurrentFrameMetadata;
}

uint32_t CClip::GetFrameCount() const
{
    const auto* info = m_spDecoder ? m_spDecoder->GetVideoInfo() : nullptr;
    return info ? info->m_TotalFrameCount.load() : 0;
}

void CClip::SetStartTime(double _startTime)
{
    m_StartTime = _startTime;
    m_EndTime = _startTime + GetLength();
}

void CClip::FadeOut(double _currentTimelineTime)
{
    ResumeIfStoppedEarly(_currentTimelineTime);
    m_EndTime = _currentTimelineTime + m_FadeOutSeconds;
}

void CClip::CancelFadeOut(double _currentTimelineTime)
{
    m_IsFadingOut.exchange(false);
    ResumeIfStoppedEarly(_currentTimelineTime);
    // No deadline: its frames end it. One worked out from the frames left at the
    // decode rate came too soon when adaptive speed (#770) slowed a streamed clip,
    // and stopped it partway, the freeze this undoes.
    m_EndTime = std::numeric_limits<double>::infinity();
}

void CClip::ResumeIfStoppedEarly(double _currentTimelineTime)
{
    if (!m_HasFinished.load() || !m_HasStartedPlaying || !m_spDecoder)
        return;
    uint32_t idx = 0;
    uint32_t maxIdx = 0;
    {
        std::shared_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
        idx = m_CurrentFrameMetadata.frameIdx;
        maxIdx = m_CurrentFrameMetadata.maxFrameIdx;
    }
    // A clip that really ran out keeps its last frame (#890); only one a fade's
    // deadline stopped, with frames still to come, plays on.
    if (maxIdx == 0 || idx >= maxIdx ||
        (m_spDecoder->DecoderThreadEnded() && m_spDecoder->QueueLength() == 0))
        return;
    g_Log->Info("Resuming %s at frame %u/%u: its fade was cut short",
                m_ClipMetadata.dreamData.uuid.c_str(), idx, maxIdx);
    // Don't owe the time it stood still: the clock would discard frames to catch up.
    m_DecoderClock.clock = _currentTimelineTime;
    m_HasFinished.exchange(false);
}

void CClip::UpdatePlaybackRate(double _newFps, double _currentTimelineTime)
{
    // The decoder clock carries the time played into the current frame, in seconds at
    // the old rate. Keep the same fraction of a frame at the new rate: at 2 fps that time
    // can be up to 0.5 s, which at 32 fps would be 16 frames owed at once, a jump ahead.
    const double oldFps = m_ClipMetadata.decodeFps;
    if (oldFps > 0.0 && _newFps > 0.0)
        m_DecoderClock.acc *= oldFps / _newFps;
    m_ClipMetadata.decodeFps = _newFps;

    // If the clip is already fading out, FadeOut() has deliberately pinned
    // m_EndTime to a "stop N seconds from now" deadline; don't un-end it.
    if (m_IsFadingOut.load())
        return;

    uint32_t idx = 0;
    uint32_t maxIdx = 0;
    {
        std::shared_lock<std::shared_mutex> lock(m_CurrentFrameMetadataLock);
        idx = m_CurrentFrameMetadata.frameIdx;
        maxIdx = m_CurrentFrameMetadata.maxFrameIdx;
    }

    // Decoder hasn't populated frame metadata yet — SetStartTime will handle
    // m_EndTime once the clip is actually started.
    if (maxIdx == 0 || _newFps <= 0.0)
        return;

    double remainingFrames = (maxIdx > idx) ? static_cast<double>(maxIdx - idx) : 0.0;
    m_EndTime = _currentTimelineTime + remainingFrames / _newFps;
}

void CClip::SkipTime(float _secondsForward)
{
    // Pass the displayed frame index to the decoder so it uses the correct base
    // for calculating the seek target, rather than its internal decoder index
    int64_t displayedFrame = static_cast<int64_t>(m_CurrentFrameMetadata.frameIdx);
    
    g_Log->Info("SkipTime: displayed frame %lld, skip %f seconds in clip %s",
                displayedFrame, _secondsForward, m_ClipMetadata.dreamData.uuid.c_str());
    
    m_spDecoder->SkipTime(_secondsForward, displayedFrame);
    m_DecoderClock.started = false;
    
    // If we were in buffering state, reset it to ensure proper rebuffering
    // This matters on successive skips
    if (m_BufferingState == BufferingState::Rebuffering) {
        m_BufferingState = BufferingState::NotBuffering;
    }
}

} // namespace ContentDecoder
