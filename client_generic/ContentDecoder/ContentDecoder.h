///////////////////////////////////////////////////////////////////////////////
//
//    electricsheep for windows - collaborative screensaver
//    Copyright 2003 Nicholas Long <nlong@cox.net>
//	  electricsheep for windows is based of software
//	  written by Scott Draves <source@electricsheep.org>
//
//    This program is free software; you can redistribute it and/or modify
//    it under the terms of the GNU General Public License as published by
//    the Free Software Foundation; either version 2 of the License, or
//    (at your option) any later version.
//
//    This program is distributed in the hope that it will be useful,
//    but WITHOUT ANY WARRANTY; without even the implied warranty of
//    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//    GNU General Public License for more details.
//
//    You should have received a copy of the GNU General Public License
//    along with this program; if not, write to the Free Software
//    Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
//
///////////////////////////////////////////////////////////////////////////////
#ifndef _CONTENTDECODER_H
#define _CONTENTDECODER_H

#include <functional>
#include <future>
#include <queue>
#include <string>
#include <string_view>
#include <memory>
#include <boost/bind.hpp>
#include <boost/thread/thread.hpp>
#include <boost/thread/xtime.hpp>
#include <boost/atomic.hpp>

//	FFmpeg headers.
extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavcodec/bsf.h"
#include "libavformat/avformat.h"
#include "libavutil/hwcontext.h"
#include "libavutil/imgutils.h"
#include "libavutil/pixdesc.h"
#include "libswscale/swscale.h"
}

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
#include <d3d11.h>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

// Must be outside extern "C": this header pulls in D3D11 types.
extern "C" {
#include "libavutil/hwcontext_d3d11va.h"
}
#endif

#include "base.h"
#include "BlockingQueue.h"
#include "Frame.h"
#include "CacheManager.h"
#include "ProgressiveHttpStream.h"

namespace ContentDecoder
{

struct sClipMetadata
{
    std::string path;
    double decodeFps = 0.0;
    Cache::Dream dreamData;
    // With no path, fetches it (a streaming link) on the decoder thread just before the
    // open, so the request never blocks the render thread (#913). Empty means it failed.
    std::function<std::string()> resolvePath;
};

struct sOpenVideoInfo
{
    sOpenVideoInfo()
        : m_pFrame(NULL), m_pFormatContext(NULL), m_pVideoCodecContext(NULL),
          m_pVideoCodec(NULL), m_pVideoStream(NULL), m_VideoStreamID(-1),
          m_TotalFrameCount(0), m_CurrentFrameIndex(0), m_SeekTargetFrame(0),
          m_DecodeFps(0.0f),
          m_NextIsSeam(false), m_ReadingTrailingFrames(false), m_ActualFrameCount(0)

    {
    }

    ~sOpenVideoInfo();

    void Reset() { m_pFormatContext = NULL; }

    bool IsOpen() { return (m_pFormatContext != NULL); }

    bool EqualsTo(sOpenVideoInfo* ovi) { return m_Path == ovi->m_Path; }

    AVFrame* m_pFrame;
    AVFormatContext* m_pFormatContext;
    AVCodecContext* m_pVideoCodecContext;
    AVBSFContext* m_pBsfContext = nullptr;
    const AVCodec* m_pVideoCodec;
    AVStream* m_pVideoStream;
    int32_t m_VideoStreamID;
    // Set by the decoder thread when it opens the file, read by CClip on the
    // main thread (#873).
    std::atomic<uint32_t> m_TotalFrameCount;
    int64_t m_CurrentFrameIndex;
    int64_t m_SeekTargetFrame;
    float m_DecodeFps;
    std::string m_Path;
    bool m_NextIsSeam;
    bool m_ReadingTrailingFrames;
    int64_t m_ActualFrameCount;
};

/*
        CContentDecoder.
        Video decoding wrapper for ffmpeg, influenced by glover.
*/
class CContentDecoder
{
    std::atomic<bool> m_bStop{true};

    SwsContext* m_pScaler;
    uint32_t m_ScalerWidth;
    uint32_t m_ScalerHeight;

    boost::thread* m_pDecoderThread;
    void ReadFramesThread();
    void OpenAndReadFramesThread();

    //	Queue for decoded frames.
    Base::CBlockingQueue<CVideoFrame*> m_FrameQueue;
    std::mutex m_FrameQueueMutex;
    //	Codec context & working objects.
    std::unique_ptr<sOpenVideoInfo> m_CurrentVideoInfo;
    AVPixelFormat m_WantedPixelFormat;
    boost::atomic<float> m_SkipForward;
    std::atomic<int64_t> m_SkipToFrame{-1};  // The displayed frame index to use as base for skip
    boost::atomic<bool> m_HasStarted{false};
    boost::atomic<bool> m_HasEnded;
    std::atomic<bool> m_OpenFailed{false};

    void Destroy();
    bool Open();
    static int InterruptIO(void* opaque);
    CVideoFrame* ReadOneFrame();
    static int DumpError(int _err);

    std::atomic<bool> m_isShuttingDown{false};
    void abortFutures();

  public:
    CContentDecoder(const uint32_t _queueLenght,
                    AVPixelFormat _wantedPixelFormat = AV_PIX_FMT_RGB24);
    virtual ~CContentDecoder();

    void signalShutdown() { m_isShuttingDown.store(true); abortFutures(); }

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    void SetD3D11Device(ID3D11Device* _device)
    {
        m_d3d11Device = _device;
    }
#elif defined(LINUX_GNU)
    // _decodeDevice: Vulkan GPU name for FFmpeg's Vulkan Video decoder (the
    // renderer's GPU); empty disables hardware decoding.
    // _gpuYUVConversion: the renderer converts 8-bit 4:2:0 YUV frames itself,
    // so they are queued as-is instead of being converted with swscale.
    void SetVulkanOutput(const std::string& _decodeDevice, bool _gpuYUVConversion)
    {
        m_VulkanDecodeDevice = _decodeDevice;
        m_GPUYUVConversion   = _gpuYUVConversion;
    }

    // Drops the process-wide reference to the shared Vulkan decode device.
    // Open decoders keep their own references, so this is safe at any time.
    static void ReleaseSharedVulkanDevice();
#endif

    void Close();
    // Hands a clip's codec context on: an open hardware one is kept for the next
    // clip of the same kind (Windows, client#879), any other is freed.
    static void ReleaseCodecContext(AVCodecContext*& ctx);
    // Frees the contexts kept by ReleaseCodecContext. Call at shutdown, once the
    // clips are gone.
    static void ReleaseIdleCodecContexts();
    // _asyncOpen opens a local file on the decoder thread, as remote URLs always
    // are, so the caller doesn't wait for the open (client#804). Start then
    // returns true and a failed open shows up later in FailedToOpen().
    bool Start(const sClipMetadata& metadata, int64_t _seekFrame = -1,
               bool _asyncOpen = false);
    void Stop();
    const sOpenVideoInfo* GetVideoInfo() const
    {
        return m_CurrentVideoInfo.get();
    }
    spCVideoFrame PopVideoFrame();
    bool HasEnded() const { return m_HasEnded.load() && !m_FrameQueue.size(); }
    bool DecoderThreadEnded() const { return m_HasEnded.load(); }  // True when decoder thread finished, regardless of queue state
    bool Stopped() const { return m_bStop.load(); };
    bool FailedToOpen() const { return m_OpenFailed.load(); }
    uint32_t QueueLength();
    uint32_t QueueCapacity() const { return static_cast<uint32_t>(m_FrameQueue.getMaxQueueElements()); }
    // The decoder stops decoding once this many frames are queued (backpressure).
    // Anything waiting for the queue to fill must wait for at most this many.
    uint32_t QueueHighWater() const
    {
        const uint32_t capacity = QueueCapacity();
        return capacity > 4 ? capacity - 4 : capacity;
    }

    // Download progress of a streaming clip, for adaptive playback speed
    // (client#770). Safe to call from the render thread. Returns false when
    // the clip isn't streaming over HTTP.
    struct StreamStats
    {
        int64_t bytesDownloaded = 0;  // total so far (monotonic)
        int64_t bytesAhead = 0;       // downloaded but not yet read by the decoder
        bool finished = false;        // whole file downloaded
    };
    bool GetStreamStats(StreamStats& _out) const;
    void ClearQueue(uint32_t leave = 0);
    void SkipTime(float _secondsForward, int64_t _displayedFrameIdx = -1)
    {
        // Store the displayed frame index first, then the skip time
        // The decoder thread will pick these up atomically
        if (_displayedFrameIdx >= 0) {
            m_SkipToFrame.store(_displayedFrameIdx);
        }
        m_SkipForward.exchange(_secondsForward);
    }
    
  private:
    std::vector<std::future<void>> m_futures;
    sClipMetadata m_Metadata;
    bool IsURL(const std::string& path);

    // libcurl-owned progressive download for HTTPS paths (ffmpeg is file/AVIO only).
    // Either our own, or the prefetcher's in-flight download of the same dream
    // (m_httpStreamShared): that one is never stopped or finalized here.
    std::shared_ptr<Network::ProgressiveHttpStream> m_httpStream;
    Network::ProgressiveHttpStream::Cursor m_httpCursor;
    bool m_httpStreamShared = false;
    // GetStreamStats() runs on another thread than the one that sets and
    // releases m_httpStream, so it reads this guarded copy and the read
    // position published by ReadPacket/SeekPacket.
    mutable std::mutex m_httpStatsMutex;
    std::shared_ptr<Network::ProgressiveHttpStream> m_httpStatsStream;
    std::atomic<int64_t> m_httpReadPos{0};
    void StopOwnedStream();
    void ReleaseStream();

    int64_t m_CacheWritePosition = 0;
    std::mutex m_CacheMutex;
    
    std::string m_CachePath;
    FILE* m_CacheFile = nullptr;
    bool m_IsStreaming = false;
    bool m_OpenOnDecoderThread = false;  // set by Start, for Open's timing label
    static int ReadPacket(void* opaque, uint8_t* buf, int buf_size);
    static int64_t SeekPacket(void* opaque, int64_t offset, int whence);
    void SetCachePath(const std::string& path);
    bool OpenCacheFile();
    void CloseCacheFile();
    void WriteToCache(const uint8_t* buf, int buf_size, int64_t position);
    std::string GenerateCacheFileName();
    std::string GetFinalFileName() const;
    
    bool IsDownloadComplete() const;
    void FinalizeCacheFile();
    
    // Static mutex to ensure atomic file renaming across all instances
    static std::mutex s_RenameMutex;

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    ComPtr<ID3D11Device> m_d3d11Device;
    static AVPixelFormat GetHWFormat(AVCodecContext* ctx,
                                     const AVPixelFormat* pix_fmts);
#elif defined(LINUX_GNU)
    std::string m_VulkanDecodeDevice;
    bool m_GPUYUVConversion = false;
    static AVBufferRef* AcquireSharedVulkanDevice(const std::string& deviceName);
#endif
};

MakeSmartPointers(CContentDecoder);

} // namespace ContentDecoder

#endif
