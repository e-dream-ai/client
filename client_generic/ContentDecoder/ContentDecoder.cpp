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

#include <boost/filesystem.hpp> // TODO: We need to unify to std::fs someday
#include <string>
#include <sys/stat.h>
#if defined(_WIN32) || defined(_WIN64)
#include <io.h>  // _commit()
#endif
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <future>
#include <fcntl.h>
#include <thread>

#include "ContentDecoder.h"
#include "Log.h"
#include "StepTimer.h"
#include "PlatformUtils.h"
#include "PathManager.h"
#include "EDreamClient.h"
#include "ProgressiveHttpStream.h"

using namespace boost;
namespace fs = std::filesystem;

namespace ContentDecoder
{

// Static mutex definition
std::mutex CContentDecoder::s_RenameMutex;

// Step-timing threshold for the per-frame decode calls. They run on the decoder
// thread, where a few milliseconds per frame is normal work, so they only log
// when one takes most of a 60 Hz refresh.
static constexpr double kSlowDecodeStepMs = 10.0;

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
// INFINIDREAM_SOFTWARE_DECODE=1 decodes on the CPU instead of D3D11VA, to tell a
// GPU decode problem from anything else.
static bool SoftwareDecodeRequested()
{
    static const bool requested = [] {
        const char* value = std::getenv("INFINIDREAM_SOFTWARE_DECODE");
        const bool on = value && *value && std::string(value) != "0";
        if (on)
            g_Log->Info("INFINIDREAM_SOFTWARE_DECODE is set: decoding on the CPU");
        return on;
    }();
    return requested;
}
#endif

#ifdef LINUX_GNU
// Prefer AV_PIX_FMT_VULKAN when the codec offers it; otherwise take the first
// software format in the list. FFmpeg only offers it when its Vulkan hwaccel
// can handle the stream, and drops it again if hwaccel init fails, so a
// software fallback needs no extra handling here.
static AVPixelFormat vulkan_get_format(AVCodecContext* /*ctx*/,
                                       const AVPixelFormat* fmts)
{
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        if (*p == AV_PIX_FMT_VULKAN)
        {
            g_Log->Info("Vulkan Video get_format: selected AV_PIX_FMT_VULKAN");
            return AV_PIX_FMT_VULKAN;
        }
    }
    g_Log->Info("Vulkan Video get_format: not offered for this stream; using software decoding");
    // Do not return fmts[0] blindly — it may be another HW format we did not set up.
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*p);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *p;
    }
    return fmts[0];
}

namespace
{
std::mutex   s_VulkanDeviceMutex;
AVBufferRef* s_VulkanDevice = nullptr;  // process-wide reference
std::string  s_VulkanDeviceName;        // GPU it was created (or failed) for
bool         s_VulkanDeviceFailed = false;
}

// Returns a new reference to the process-wide FFmpeg Vulkan device on
// deviceName, creating it on first use, or nullptr if that failed. Creating a
// Vulkan instance and device per clip would be slow; FFmpeg serialises queue
// access between the decoders sharing it.
AVBufferRef* CContentDecoder::AcquireSharedVulkanDevice(const std::string& deviceName)
{
    std::lock_guard<std::mutex> lock(s_VulkanDeviceMutex);
    if (s_VulkanDeviceName != deviceName)
    {
        av_buffer_unref(&s_VulkanDevice);
        s_VulkanDeviceName   = deviceName;
        s_VulkanDeviceFailed = false;
    }
    if (!s_VulkanDevice && !s_VulkanDeviceFailed)
    {
        // A non-numeric device string selects the GPU whose name contains it.
        const int ret = av_hwdevice_ctx_create(&s_VulkanDevice, AV_HWDEVICE_TYPE_VULKAN,
                                               deviceName.c_str(), nullptr, 0);
        if (ret < 0)
        {
            char err[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(ret, err, sizeof(err));
            g_Log->Warning("Vulkan Video: decode device creation failed on %s (%s); "
                           "using software decoding", deviceName.c_str(), err);
            s_VulkanDeviceFailed = true;
        }
        else
        {
            g_Log->Info("Vulkan Video: decode device created on %s", deviceName.c_str());
        }
    }
    return s_VulkanDevice ? av_buffer_ref(s_VulkanDevice) : nullptr;
}

void CContentDecoder::ReleaseSharedVulkanDevice()
{
    std::lock_guard<std::mutex> lock(s_VulkanDeviceMutex);
    av_buffer_unref(&s_VulkanDevice);
    s_VulkanDeviceName.clear();
    s_VulkanDeviceFailed = false;
}
#elif defined(MAC)
// Prefer AV_PIX_FMT_VIDEOTOOLBOX so frames arrive as CVPixelBufferRef in
// data[3], which TextureFlatMetal::BindFrame / GetPixelBuffer expects.
static AVPixelFormat vt_get_format(AVCodecContext* /*ctx*/,
                                   const AVPixelFormat* fmts)
{
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_VIDEOTOOLBOX) return AV_PIX_FMT_VIDEOTOOLBOX;
    // Do not return fmts[0] blindly — it may be another HW format we did not set up.
    for (const AVPixelFormat* p = fmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*p);
        if (desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            return *p;
    }
    return fmts[0];
}
#endif

static void AVCodecLogCallback(void* /*_avcl*/, int _level, const char* _fmt,
                               va_list _vl)
{
    // Format the log message using vsnprintf
    char buf[1024];
    vsnprintf(buf, sizeof(buf), _fmt, _vl);
    if (_level == AV_LOG_ERROR)
    {
        g_Log->Error("FFmpeg error: %s", buf);
    }
    else if (_level == AV_LOG_WARNING)
    {
        g_Log->Warning("FFmpeg warning: %s", buf);
    }
    else
    {
        // g_Log->Info("FFmpeg info: %s", buf);
    }
}
/*
 CContentDecoder.
 
 */
CContentDecoder::CContentDecoder(const uint32_t _queueLenght,
                                 AVPixelFormat _wantedFormat)
{
    g_Log->Info("CContentDecoder()");
    //	We want errors!
    av_log_set_level(AV_LOG_ERROR);
    m_pScaler = nullptr;
    m_ScalerWidth = 0;
    m_ScalerHeight = 0;
    m_pDecoderThread = nullptr;
    m_FrameQueue.setMaxQueueElements(_queueLenght);
    m_WantedPixelFormat = _wantedFormat;
    m_bStop = true;
    m_CurrentVideoInfo = nullptr;
    m_CacheFile = nullptr;
    m_CacheWritePosition = 0;
    m_IsStreaming = false;
    av_log_set_callback(AVCodecLogCallback);
}

CContentDecoder::~CContentDecoder()
{
    Stop();
    // The decoder thread is gone: free the frames still queued. Close() does this too,
    // but a decoder destroyed without it (a skipped clip) leaked a queue's worth of
    // decoded frames (#871, found by LeakSanitizer).
    ClearQueue();

    // Only wait for futures if we're not in a shutdown state
    if (!m_isShuttingDown.load()) {
        g_Log->Info("Ensuring futures are closed normally");
        for (auto& future : m_futures) {
            future.wait();
        }
        g_Log->Info("Futures are closed");
    } else {
        g_Log->Info("Shutdown detected, aborting futures");
        abortFutures();
    }

    ReleaseStream();
    // Aborted or incomplete stream: discard the partial .tmp.
    // FinalizeCacheFile clears m_CachePath after a successful rename.
    if (!m_CachePath.empty())
    {
        std::error_code ec;
        fs::remove(m_CachePath, ec);
        m_CachePath.clear();
    }

    Destroy();
}

void CContentDecoder::Destroy()
{
    g_Log->Info("Destroy()");
    if (m_pScaler)
    {
        g_Log->Info("deleting m_pScalar");
        sws_freeContext(m_pScaler);
        m_pScaler = nullptr;
    }
    if (m_CurrentVideoInfo && m_CurrentVideoInfo->m_pVideoCodecContext)
    {
        ReleaseCodecContext(m_CurrentVideoInfo->m_pVideoCodecContext);
        av_bsf_free(&m_CurrentVideoInfo->m_pBsfContext);
    }
}

void CContentDecoder::abortFutures() {
    // First mark all operations as needing to stop
    m_HasEnded.store(true);

    StopOwnedStream();

    // Close cache file immediately if open
    CloseCacheFile();
    
    // Clear any pending futures
    m_futures.clear();
}


int CContentDecoder::DumpError(int _err)
{
    if (_err < 0)
    {
#ifdef MAC
        // FFmpeg error codes are negated four-character tags. Spell the tag out in a local
        // array: a compound literal here was a temporary, gone before it was logged
        // (found by AddressSanitizer, client#733).
        const int tag = -_err;
        const char errStr[] = {(char)(tag & 0xFF), (char)((tag >> 8) & 0xFF),
                               (char)((tag >> 16) & 0xFF), (char)((tag >> 24) & 0xFF), 0};
#else
        std::string numStr = std::to_string(_err);
        const char* errStr = numStr.c_str();
#endif
        switch (_err)
        {

            case AVERROR_INVALIDDATA:
                g_Log->Error("FFmpeg error %s: Error while parsing header",
                             errStr);
                break;
            case AVERROR(EIO):
                g_Log->Error(
                             "FFmpeg error %s: I/O error occured. Usually that means "
                             "that input file is truncated and/or corrupted.",
                    errStr);
                break;
            case AVERROR(ENOMEM):
                g_Log->Error("FFmpeg error %s: Memory allocation error occured",
                             errStr);
                break;
            case AVERROR(ENOENT):
                g_Log->Error("FFmpeg error %s: ENOENT", errStr);
                break;
            default:
                g_Log->Error("FFmpeg error %s: Error while opening file",
                             errStr);
                break;
        }
    }
    return _err;
}

bool CContentDecoder::IsURL(const std::string& path)
{
    return path.substr(0, 7) == "http://" || path.substr(0, 8) == "https://";
}

int CContentDecoder::InterruptIO(void* opaque)
{
    auto* decoder = static_cast<CContentDecoder*>(opaque);
    return decoder &&
           (decoder->m_bStop.load() || decoder->m_isShuttingDown.load());
}

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
// Idle D3D11VA codec contexts, kept open for the next clip (client#879).
//
// Freeing a codec context destroys its D3D11 video decoder, and on Intel graphics a
// later decode submit of the clip then playing stalls for 40-50 ms with the D3D11
// context lock held (about 6 s after the free), so the renderer misses a refresh or
// two at every clip change. Dreams in a playlist nearly always share codec and size,
// so a finished clip's context is flushed and handed to the next clip that matches.
// That also saves creating a decoder and its 32-surface pool for every clip.
namespace
{
// What a context was opened for; hangs on AVCodecContext::opaque.
struct CodecKey
{
    AVCodecID codecId;
    int width;
    int height;
    int format;
    int profile;
    ID3D11Device* device;  // not a reference: the context's hw device holds one

    bool operator==(const CodecKey& o) const
    {
        return codecId == o.codecId && width == o.width && height == o.height &&
               format == o.format && profile == o.profile && device == o.device;
    }
};

CodecKey MakeCodecKey(const AVCodecParameters* par, ID3D11Device* device)
{
    return {par->codec_id, par->width, par->height, par->format, par->profile, device};
}

// One playing and one preloading clip is the steady state, so two idle contexts
// cover a playlist of one kind of dream; a third allows for a second kind.
constexpr size_t kMaxIdleCodecContexts = 3;
std::mutex s_IdleCodecMutex;
std::vector<AVCodecContext*> s_IdleCodecContexts;  // oldest first

void FreeCodecContext(AVCodecContext*& ctx)
{
    if (!ctx)
        return;
    delete static_cast<CodecKey*>(ctx->opaque);
    ctx->opaque = nullptr;
    avcodec_free_context(&ctx);
}

AVCodecContext* TakeIdleCodecContext(const CodecKey& key)
{
    std::lock_guard<std::mutex> lock(s_IdleCodecMutex);
    for (auto it = s_IdleCodecContexts.begin(); it != s_IdleCodecContexts.end(); ++it)
    {
        const auto* idleKey = static_cast<const CodecKey*>((*it)->opaque);
        if (idleKey && *idleKey == key)
        {
            AVCodecContext* ctx = *it;
            s_IdleCodecContexts.erase(it);
            return ctx;
        }
    }
    return nullptr;
}
} // namespace

void CContentDecoder::ReleaseIdleCodecContexts()
{
    std::vector<AVCodecContext*> idle;
    {
        std::lock_guard<std::mutex> lock(s_IdleCodecMutex);
        idle.swap(s_IdleCodecContexts);
    }
    for (AVCodecContext*& ctx : idle)
        FreeCodecContext(ctx);
}
#else
void CContentDecoder::ReleaseIdleCodecContexts() {}
#endif

// Done with a clip's codec context: keep an open D3D11VA one for the next clip, free
// any other.
void CContentDecoder::ReleaseCodecContext(AVCodecContext*& ctx)
{
    if (!ctx)
        return;
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    const auto* key = static_cast<const CodecKey*>(ctx->opaque);
    const bool reusable = key && avcodec_is_open(ctx) && ctx->hw_device_ctx &&
                          key->device && key->device->GetDeviceRemovedReason() == S_OK;
    if (reusable)
    {
        {
            // Drop the old clip's reference frames, as a seek does.
            std::lock_guard<std::recursive_mutex> d3dCtxLock(GetD3D11ImmediateContextMutex());
            avcodec_flush_buffers(ctx);
        }
        AVCodecContext* evicted = nullptr;
        {
            std::lock_guard<std::mutex> lock(s_IdleCodecMutex);
            s_IdleCodecContexts.push_back(ctx);
            if (s_IdleCodecContexts.size() > kMaxIdleCodecContexts)
            {
                evicted = s_IdleCodecContexts.front();
                s_IdleCodecContexts.erase(s_IdleCodecContexts.begin());
            }
        }
        ctx = nullptr;
        FreeCodecContext(evicted);
        return;
    }
    FreeCodecContext(ctx);
#else
    avcodec_free_context(&ctx);
#endif
}

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
// When ffmpeg's D3D11VA lock callbacks (set in Open) took the shared context lock on
// this thread, for timing how long they hold it. The lock is recursive.
static thread_local int t_D3DLockDepth = 0;
static thread_local std::chrono::steady_clock::time_point t_D3DLockStart;

// Prefers AV_PIX_FMT_D3D11 when available; falls back to first software format.
// Also creates the hw_frames_ctx here because coded_width/coded_height are only
// finalized by the time get_format is invoked (they may differ from codecpar
// display dimensions, e.g. 1088 vs 1080 for H264 macroblock alignment).
// Setting hw_frames_ctx here is the documented FFmpeg approach for custom pools.
AVPixelFormat CContentDecoder::GetHWFormat(AVCodecContext* ctx,
                                            const AVPixelFormat* pix_fmts)
{
    // Trimmed ffmpeg builds may list AV_PIX_FMT_D3D11 without compiling hevc_d3d11va2.
    // Selecting D3D11 then crashes in avcodec_send_packet / software pred with null planes.
    // Only take D3D11 when the codec advertises HW_DEVICE_CTX support for it.
    auto codecSupportsD3D11 = [](const AVCodecContext* c) -> bool {
        if (!c || !c->codec)
            return false;
        for (int i = 0;; ++i)
        {
            const AVCodecHWConfig* cfg = avcodec_get_hw_config(c->codec, i);
            if (!cfg)
                return false;
            if (cfg->pix_fmt == AV_PIX_FMT_D3D11 &&
                (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                cfg->device_type == AV_HWDEVICE_TYPE_D3D11VA)
                return true;
        }
    };

    const bool d3d11Ok = codecSupportsD3D11(ctx) && ctx->hw_device_ctx;

    for (const AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        if (*p != AV_PIX_FMT_D3D11 || !d3d11Ok)
            continue;

        AVBufferRef* framesRef = av_hwframe_ctx_alloc(ctx->hw_device_ctx);
        if (!framesRef)
            break;

        auto* framesCtx = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
        framesCtx->format            = AV_PIX_FMT_D3D11;
        framesCtx->sw_format         = AV_PIX_FMT_NV12;
        framesCtx->width             = ctx->coded_width;
        framesCtx->height            = ctx->coded_height;
        // Pool of 32: decoder needs ~8 DPB refs + ~16 frame-queue slots + margin.
        framesCtx->initial_pool_size = 32;

        auto* d3d11Frames = reinterpret_cast<AVD3D11VAFramesContext*>(framesCtx->hwctx);
        // D3D11_BIND_SHADER_RESOURCE is required to create SRVs for the Y/UV planes.
        d3d11Frames->BindFlags = D3D11_BIND_DECODER | D3D11_BIND_SHADER_RESOURCE;

        Base::CStepTimer framesInitTimer("decoder av_hwframe_ctx_init");
        const int framesInitResult = av_hwframe_ctx_init(framesRef);
        framesInitTimer.Stop();
        if (framesInitResult != 0)
        {
            g_Log->Warning("D3D11VA get_format: av_hwframe_ctx_init failed; falling back to software");
            av_buffer_unref(&framesRef);
            break;
        }

        av_buffer_unref(&ctx->hw_frames_ctx);
        ctx->hw_frames_ctx = framesRef;
        g_Log->Info("D3D11VA get_format: hw_frames_ctx set (coded %dx%d, pool %d)",
                    ctx->coded_width, ctx->coded_height,
                    framesCtx->initial_pool_size);
        g_Log->Info("D3D11VA get_format: selected AV_PIX_FMT_D3D11");
        return AV_PIX_FMT_D3D11;
    }

    // pix_fmts[0] is often a legacy HW format (e.g. D3D11VA_VLD / DXVA2_VLD), not software.
    // Picking those without the matching old-style hwaccel setup yields null frame planes and
    // crashes inside software intra prediction (pred_planar writing near 0x0).
    for (const AVPixelFormat* p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p)
    {
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(*p);
        if (!desc || (desc->flags & AV_PIX_FMT_FLAG_HWACCEL))
            continue;
        g_Log->Warning("D3D11VA get_format: AV_PIX_FMT_D3D11 not offered; using software format %d",
                       (int)*p);
        return *p;
    }

    g_Log->Warning("D3D11VA get_format: no software format in list; using first offered %d",
                   (int)pix_fmts[0]);
    return pix_fmts[0];
}
#endif

// Frees an AVIOContext from avio_alloc_context and its buffer (which ffmpeg may have
// replaced while probing). Formats opened with AVFMT_FLAG_CUSTOM_IO leave it to us.
static void FreeCustomIO(AVIOContext*& io)
{
    if (!io)
        return;
    av_freep(&io->buffer);
    avio_context_free(&io);
}

bool CContentDecoder::Open()
{
    auto ovi = m_CurrentVideoInfo.get();
    if (ovi == nullptr)
        return false;
    
    std::string _filename = ovi->m_Path;
    ovi->m_TotalFrameCount = 0;
    g_Log->Info("Opening: %s", _filename.c_str());
    // Remote files and preloaded local ones open on the decoder thread; other
    // local files on the caller (player/render) thread (see Start). client#798, #804.
    Base::CStepTimer openTimer(IsURL(_filename)        ? "decoder Open total (remote, decoder thread)"
                               : m_OpenOnDecoderThread ? "decoder Open total (local, decoder thread)"
                                                       : "decoder Open total (local, caller thread)");

    AVIOContext* customIO = nullptr;  // our own I/O for a streamed open; see FreeCustomIO
    if (IsURL(_filename))
    {
        m_IsStreaming = true;
        m_CacheWritePosition = 0;

        const std::string& uuid = m_Metadata.dreamData.uuid;
        auto stopped = [this]() {
            return m_bStop.load() || m_isShuttingDown.load();
        };
        m_httpCursor = Network::ProgressiveHttpStream::Cursor{0, stopped};

        // The prefetcher may already be downloading this dream: read its
        // download instead of fetching a second copy (client#706). It keeps
        // going and caches the dream even if this clip is skipped.
        auto& registry = Network::DownloadRegistry::Instance();
        m_httpStream = registry.Attach(uuid, stopped);
        m_httpStreamShared = m_httpStream != nullptr;
        if (m_httpStreamShared)
        {
            g_Log->Info("Attaching to in-flight download of %s (%s)", uuid.c_str(),
                        m_httpStream->Label().c_str());
        }
        else
        {
            // Generate a cache file path
            std::string cacheFileName = GenerateCacheFileName();
            SetCachePath(cacheFileName);

            // libcurl owns the HTTPS byte stream; ffmpeg only sees a custom AVIO
            // over the progressive on-disk cache (file protocol / no network).
            m_httpStream = std::make_shared<Network::ProgressiveHttpStream>();
            // Abort the curl worker when the clip stops (skip/Next/seek/
            // teardown). Only dreams that play to the end are cached;
            // interrupted downloads discard their .tmp.
            if (!m_httpStream->Start(_filename, m_CachePath,
                                    /*downloadAbort=*/stopped))
            {
                g_Log->Warning("Failed to start progressive download for %s",
                               _filename.c_str());
                m_httpStream.reset();
                return false;
            }
            // Keeps the prefetcher off this dream while we stream it. Another
            // clip of the same dream may already hold the entry; that's fine.
            const bool registered = registry.AddPrivate(uuid, m_httpStream);
            g_Log->Info("Private download of %s (%s, registered=%d)", uuid.c_str(),
                        m_httpStream->Label().c_str(), registered ? 1 : 0);
        }

        m_httpReadPos.store(0);
        {
            std::lock_guard<std::mutex> statsLock(m_httpStatsMutex);
            m_httpStatsStream = m_httpStream;
        }

        constexpr int kIOBufferSize = 32768;
        unsigned char* buffer = static_cast<unsigned char*>(av_malloc(kIOBufferSize));
        if (!buffer) {
            g_Log->Error("Failed to allocate I/O buffer");
            return false;
        }

        AVIOContext* custom_io = avio_alloc_context(
            buffer, kIOBufferSize, 0, this, &CContentDecoder::ReadPacket, nullptr, &CContentDecoder::SeekPacket);

        if (!custom_io) {
            g_Log->Error("Failed to allocate custom I/O context");
            av_free(buffer);
            return false;
        }

        ovi->m_pFormatContext = avformat_alloc_context();
        if (!ovi->m_pFormatContext)
        {
            g_Log->Error("Failed to allocate format context for %s", _filename.c_str());
            FreeCustomIO(custom_io);
            return false;
        }
        AVIOInterruptCB interruptCallback{&CContentDecoder::InterruptIO, this};
        ovi->m_pFormatContext->interrupt_callback = interruptCallback;
        ovi->m_pFormatContext->pb = custom_io;
        ovi->m_pFormatContext->flags |= AVFMT_FLAG_CUSTOM_IO;
        customIO = custom_io;
    } else {
        m_IsStreaming = false;
    }
    
    // Open input, whether it's a file or URL
    AVDictionary* options = nullptr;
    av_dict_set(&options, "probesize", "10000000", 0);  //
    av_dict_set(&options, "analyzeduration", "0", 0);
    int openInputResult;
    {
        Base::CStepTimer timer("decoder avformat_open_input");
        openInputResult = avformat_open_input(&ovi->m_pFormatContext, m_IsStreaming ? nullptr : _filename.c_str(), nullptr, &options);
    }
    av_dict_free(&options);
    if (DumpError(openInputResult) < 0)
    {
        g_Log->Warning("Failed to open %s...", _filename.c_str());
        // avformat_open_input freed the format context but not our AVIOContext
        // (AVFMT_FLAG_CUSTOM_IO), so each interrupted streamed open leaked it and its
        // probe buffer (#871, found by LeakSanitizer).
        FreeCustomIO(customIO);
        return false;
    }

    int streamInfoResult;
    {
        Base::CStepTimer timer("decoder avformat_find_stream_info");
        streamInfoResult = avformat_find_stream_info(ovi->m_pFormatContext, nullptr);
    }
    if (DumpError(streamInfoResult) < 0)
    {
        g_Log->Error("av_find_stream_info failed with %s...", _filename.c_str());
        return false;
    }

    //	Find video stream;
    ovi->m_VideoStreamID = -1;
    for (uint32_t i = 0; i < ovi->m_pFormatContext->nb_streams; i++)
    {
        if (ovi->m_pFormatContext->streams[i]->codecpar->codec_type ==
            AVMEDIA_TYPE_VIDEO)
        {
            ovi->m_pVideoStream = ovi->m_pFormatContext->streams[i];
            ovi->m_VideoStreamID = static_cast<int32_t>(i);
            break;
        }
    }
    if (ovi->m_VideoStreamID == -1)
    {
        g_Log->Error("Could not find video stream in %s", _filename.c_str());
        return false;
    }
    const auto& codecPar =
    ovi->m_pFormatContext->streams[ovi->m_VideoStreamID]->codecpar;
    ovi->m_pVideoCodec = avcodec_find_decoder(codecPar->codec_id);
    // A context left open by an earlier clip of the same kind is ready to decode
    // (see s_IdleCodecContexts); only a new one needs the setup below.
    bool reusedCodecContext = false;
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    if (m_d3d11Device && !SoftwareDecodeRequested())
    {
        ovi->m_pVideoCodecContext =
            TakeIdleCodecContext(MakeCodecKey(codecPar, m_d3d11Device.Get()));
        reusedCodecContext = ovi->m_pVideoCodecContext != nullptr;
    }
#endif
    if (!reusedCodecContext)
        ovi->m_pVideoCodecContext = avcodec_alloc_context3(ovi->m_pVideoCodec);
    if (codecPar->codec_id == AV_CODEC_ID_H264)
    {
        const AVBitStreamFilter* bsf = av_bsf_get_by_name("h264_mp4toannexb");
        if (!bsf)
        {
            g_Log->Error("FFmpeg error: av_bsf_get_by_name() failed");
            return false;
        }
        if (DumpError(av_bsf_alloc(bsf, &ovi->m_pBsfContext)))
        {
            g_Log->Error("FFmpeg error: av_bsf_alloc() failed");
            return false;
        }
        avcodec_parameters_copy(ovi->m_pBsfContext->par_in, codecPar);
        if (DumpError(av_bsf_init(ovi->m_pBsfContext)))
        {
            g_Log->Error("FFmpeg error: av_bsf_init() failed");
            return false;
        }
    } else if (codecPar->codec_id == AV_CODEC_ID_HEVC) {
        const AVBitStreamFilter* bsf = av_bsf_get_by_name("hevc_mp4toannexb");
        
        if (!bsf)
        {
            g_Log->Error("FFmpeg error: av_bsf_get_by_name() failed");
            return false;
        }
        if (DumpError(av_bsf_alloc(bsf, &ovi->m_pBsfContext)))
        {
            g_Log->Error("FFmpeg error: av_bsf_alloc() failed");
            return false;
        }
        avcodec_parameters_copy(ovi->m_pBsfContext->par_in, codecPar);
        if (DumpError(av_bsf_init(ovi->m_pBsfContext)))
        {
            g_Log->Error("FFmpeg error: av_bsf_init() failed");
            return false;
        }
        
    } else {
        printf("unknown codec?");
        g_Log->Error("unknown codec? ");
        return false;
    }
    Base::CStepTimer hwDeviceTimer("decoder hw device setup");
#if USE_HW_ACCELERATION
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
    // D3D11VA: share the renderer's ID3D11Device so decoded textures stay on
    // the same GPU and can be sampled directly without a CPU round-trip.
    if (reusedCodecContext)
    {
        g_Log->Info("Reusing an open D3D11VA decoder");
    }
    else if (m_d3d11Device && !SoftwareDecodeRequested())
    {
        AVBufferRef* hwDevCtxBuf = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (hwDevCtxBuf)
        {
            auto* hwDevCtx = reinterpret_cast<AVHWDeviceContext*>(hwDevCtxBuf->data);
            auto* d3d11vaCtx = reinterpret_cast<AVD3D11VADeviceContext*>(hwDevCtx->hwctx);
            // Freeing the hw device context releases device (and device_context), so it
            // needs a reference of its own. Without this AddRef, every freed context
            // released the shared device once too often; that stayed hidden while
            // decoders leaked their queued frames, which held those contexts, until #876.
            d3d11vaCtx->device = m_d3d11Device.Get();
            d3d11vaCtx->device->AddRef();
            m_d3d11Device->GetImmediateContext(&d3d11vaCtx->device_context);

            // Prevent two decoder threads from interleaving their D3D11VA
            // BeginFrame→Execute→EndFrame sequences on the shared ID3D11VideoContext.
            // Each lambda uses the process-wide immediate-context mutex so decode
            // and render context calls are serialized through the same lock.
            // With step timing on, also log how long ffmpeg held the lock: the
            // renderer waits for it at the start of every frame (client#879).
            d3d11vaCtx->lock = [](void* ctx) {
                static_cast<std::recursive_mutex*>(ctx)->lock();
                if (Base::StepTimingEnabled() && t_D3DLockDepth++ == 0)
                    t_D3DLockStart = std::chrono::steady_clock::now();
            };
            d3d11vaCtx->unlock = [](void* ctx) {
                const bool outermost = Base::StepTimingEnabled() && --t_D3DLockDepth == 0;
                static_cast<std::recursive_mutex*>(ctx)->unlock();
                if (outermost)
                {
                    const double ms = std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - t_D3DLockStart)
                                          .count();
                    if (ms >= Base::StepTimingThresholdMs())
                        g_Log->Info("Slow step decoder D3D11VA context lock held ms=%.1f", ms);
                }
            };
            d3d11vaCtx->lock_ctx = &GetD3D11ImmediateContextMutex();

            if (av_hwdevice_ctx_init(hwDevCtxBuf) == 0)
            {
                ovi->m_pVideoCodecContext->hw_device_ctx = hwDevCtxBuf;
                ovi->m_pVideoCodecContext->get_format = CContentDecoder::GetHWFormat;
                ovi->m_pVideoCodecContext->opaque =
                    new CodecKey(MakeCodecKey(codecPar, m_d3d11Device.Get()));
                // hw_frames_ctx is created inside GetHWFormat where coded_width/coded_height
                // are known, ensuring the correct padded dimensions and D3D11_BIND_SHADER_RESOURCE.
                g_Log->Info("D3D11VA hw device created successfully");
            }
            else
            {
                g_Log->Warning("D3D11VA init failed; falling back to software decode");
                av_buffer_unref(&hwDevCtxBuf);
            }
        }
        else
        {
            g_Log->Warning("av_hwdevice_ctx_alloc(D3D11VA) failed; falling back to software decode");
        }
    }
    else if (m_d3d11Device)
    {
        g_Log->Info("Software decode (INFINIDREAM_SOFTWARE_DECODE)");
    }
    else
    {
        g_Log->Warning("No D3D11 device set on decoder; falling back to software decode");
    }
#elif defined(LINUX_GNU)
    // Vulkan Video on the renderer's GPU. The renderer leaves the device name
    // empty when its GPU has no Vulkan Video decode.
    if (!m_VulkanDecodeDevice.empty())
    {
        if (AVBufferRef* hwDevice = AcquireSharedVulkanDevice(m_VulkanDecodeDevice))
        {
            ovi->m_pVideoCodecContext->hw_device_ctx = hwDevice;
            ovi->m_pVideoCodecContext->get_format    = vulkan_get_format;
        }
    }
#else
    // macOS: VideoToolbox
    // Frames arrive as CVPixelBufferRef in data[3], which
    // TextureFlatMetal::GetPixelBuffer() and BindFrame() expect.
    // Without this init, the codec outputs software YUV and data[3] is null,
    // causing a crash inside RendererMetal when it tries to create Metal textures.
    {
        AVBufferRef* hw_ctx = nullptr;
        if (av_hwdevice_ctx_create(&hw_ctx, AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
                                   nullptr, nullptr, 0) == 0)
        {
            ovi->m_pVideoCodecContext->hw_device_ctx = av_buffer_ref(hw_ctx);
            ovi->m_pVideoCodecContext->get_format     = vt_get_format;
            av_buffer_unref(&hw_ctx);
            g_Log->Info("VideoToolbox hardware decoding enabled");
        }
        else
        {
            g_Log->Error("VideoToolbox unavailable — using software decoding (expect crash)");
        }
    }
#endif
#endif
    hwDeviceTimer.Stop();
    // Copy codec parameters before open. When mp4toannexb BSF is active, use
    // par_out (annex-B extradata) — stream codecpar is HVCC/AVCC length-prefixed
    // and mismatches annex-B packets, causing "Invalid NAL unit size" and zero frames.
    const AVCodecParameters* paramsForCodec =
        ovi->m_pBsfContext ? ovi->m_pBsfContext->par_out : codecPar;
    if (!reusedCodecContext &&
        DumpError(avcodec_parameters_to_context(ovi->m_pVideoCodecContext,
                                               paramsForCodec)) < 0)
    {
        g_Log->Error("avcodec_parameters_to_context failed for %s", _filename.c_str());
        return false;
    }

    // Initialize the codec context
    ovi->m_pFormatContext->flags |= AVFMT_FLAG_IGNIDX;   //	Ignore index.
    ovi->m_pFormatContext->flags |= AVFMT_FLAG_NONBLOCK; //	Do not
    // block when reading packets from input.
    int codecOpenResult = 0;
    if (!reusedCodecContext)
    {
        Base::CStepTimer timer("decoder avcodec_open2");
        codecOpenResult = avcodec_open2(ovi->m_pVideoCodecContext, ovi->m_pVideoCodec, nullptr);
    }
    if (DumpError(codecOpenResult) < 0)
    {
        g_Log->Error("avcodec_open failed for %s", _filename.c_str());
        return false;
    }
    ovi->m_pFrame = av_frame_alloc();
    
    
    if (ovi->m_pVideoStream->nb_frames > 0)
        ovi->m_TotalFrameCount =
        static_cast<uint32_t>(ovi->m_pVideoStream->nb_frames);
    else
        ovi->m_TotalFrameCount = uint32_t((
                                           (((double)ovi->m_pFormatContext->duration / (double)AV_TIME_BASE)) /
                                           av_q2d(ovi->m_pVideoStream->avg_frame_rate) +
                                           .5));
    
    ovi->m_ReadingTrailingFrames = false;
    g_Log->Info("Open done()");
    
    return true;
}

/*
 */
void CContentDecoder::Close()
{
    g_Log->Info("Closing...");
    Stop();
    ClearQueue();
    FinalizeCacheFile();
    
    if (m_CurrentVideoInfo && m_CurrentVideoInfo->m_pFormatContext)
    {
        if (m_IsStreaming && m_CurrentVideoInfo->m_pFormatContext->pb)
        {
            av_freep(&m_CurrentVideoInfo->m_pFormatContext->pb->buffer);
            avio_context_free(&m_CurrentVideoInfo->m_pFormatContext->pb);
        }
        avformat_close_input(&m_CurrentVideoInfo->m_pFormatContext);
    }

    ReleaseStream();

    CloseCacheFile();
    m_CacheWritePosition = 0;

    Destroy();

    g_Log->Info("closed...");
}

int CContentDecoder::ReadPacket(void* opaque, uint8_t* buf, int buf_size)
{
    CContentDecoder* decoder = static_cast<CContentDecoder*>(opaque);
    if (!decoder->m_httpStream)
        return AVERROR(EIO);
    const int n = decoder->m_httpStream->Read(decoder->m_httpCursor, buf, buf_size);
    decoder->m_httpReadPos.store(decoder->m_httpCursor.pos);
    return n;
}

int64_t CContentDecoder::SeekPacket(void* opaque, int64_t offset, int whence)
{
    CContentDecoder* decoder = static_cast<CContentDecoder*>(opaque);
    if (!decoder->m_httpStream)
        return -1;
    const int64_t r = decoder->m_httpStream->Seek(decoder->m_httpCursor, offset, whence);
    decoder->m_httpReadPos.store(decoder->m_httpCursor.pos);
    return r;
}

bool CContentDecoder::GetStreamStats(StreamStats& _out) const
{
    std::shared_ptr<Network::ProgressiveHttpStream> stream;
    {
        std::lock_guard<std::mutex> lock(m_httpStatsMutex);
        stream = m_httpStatsStream;
    }
    if (!stream)
        return false;
    _out.bytesDownloaded = stream->BytesDownloaded();
    _out.finished = stream->Finished();
    _out.bytesAhead = stream->AvailableFrom(m_httpReadPos.load());
    return true;
}

void CContentDecoder::StopOwnedStream()
{
    // A shared stream belongs to the prefetcher; our reads are already
    // unblocked by m_httpCursor.interrupt.
    if (m_httpStream && !m_httpStreamShared)
        m_httpStream->Stop();
}

void CContentDecoder::ReleaseStream()
{
    {
        std::lock_guard<std::mutex> statsLock(m_httpStatsMutex);
        m_httpStatsStream.reset();
    }
    if (!m_httpStream)
        return;
    g_Log->Info("Releasing %s download of %s (%s, readers=%d done=%d finished=%d)",
                m_httpStreamShared ? "shared" : "private",
                m_Metadata.dreamData.uuid.c_str(), m_httpStream->Label().c_str(),
                m_httpStream->Readers(), m_httpStream->Done() ? 1 : 0,
                m_httpStream->Finished() ? 1 : 0);
    StopOwnedStream();
    if (m_httpStreamShared)
        m_httpStream->RemoveReader();
    else
        Network::DownloadRegistry::Instance().Remove(m_Metadata.dreamData.uuid,
                                                     m_httpStream.get());
    m_httpStream.reset();
    m_httpStreamShared = false;
}

CVideoFrame* CContentDecoder::ReadOneFrame()
{
    sOpenVideoInfo* ovi = m_CurrentVideoInfo.get();
    if (ovi == nullptr)
        return nullptr;

    AVFormatContext* pFormatContext = ovi->m_pFormatContext;

    if (!pFormatContext)
        return nullptr;

    AVRational timeBase =
    pFormatContext->streams[ovi->m_VideoStreamID]->time_base;
    double frameRate = av_q2d(
                             pFormatContext->streams[ovi->m_VideoStreamID]->avg_frame_rate);
    AVPacket* packet;
    AVPacket* filteredPacket;
    int frameDecoded = 0;
    int eagainCount = 0;
    auto readOneFrameStart = std::chrono::steady_clock::now();
    AVFrame* pFrame = ovi->m_pFrame;
    AVCodecContext* pVideoCodecContext = ovi->m_pVideoCodecContext;
    CVideoFrame* pVideoFrame = nullptr;
    int64_t frameNumber = 0;
    
    while (true)
    {
        packet = av_packet_alloc();
        filteredPacket = av_packet_alloc();
        
        // Handle packet reading vs flushing
        bool endOfPackets = false;
        if (!ovi->m_ReadingTrailingFrames)
        {
            auto t0 = std::chrono::steady_clock::now();
            int avrf_ret = av_read_frame(pFormatContext, packet);
            auto avrfMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (avrfMs > 500) {
                g_Log->Warning("ReadOneFrame: av_read_frame SLOW (%lldms) ret=%d seekTarget=%lld frame=%lld",
                               (long long)avrfMs, avrf_ret,
                               (long long)ovi->m_SeekTargetFrame,
                               (long long)ovi->m_CurrentFrameIndex);
            }
            if (avrf_ret < 0)
            {
                // Reached end of packets, now flush decoder
                ovi->m_ReadingTrailingFrames = true;
                endOfPackets = true;
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                
                // Send NULL packet to start flushing
                int flushRet = avcodec_send_packet(pVideoCodecContext, nullptr);
                if (flushRet < 0 && flushRet != AVERROR_EOF) {
                    char errTag[5] = { (char)(-flushRet & 0xFF), (char)((-flushRet >> 8) & 0xFF), (char)((-flushRet >> 16) & 0xFF), (char)((-flushRet >> 24) & 0xFF), 0 };
                    g_Log->Error("Error starting decoder flush: %s", errTag);
                    return nullptr;
                }
                
                // Try to get a frame from the flushed decoder
                packet = av_packet_alloc();
                filteredPacket = av_packet_alloc();
            }
            else if (packet->stream_index != ovi->m_VideoStreamID)
            {
                // Another stream's packet (audio, say). Checked here, before the bit
                // stream filter, which takes the packet and blanks its stream_index.
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                continue;
            }
        }
        else
        {
            // We're in flushing mode, no more packets to read
            endOfPackets = true;
        }
        
        int ret = 0;
        AVPacket* packetToSend = nullptr;
        
        // Only process packet through BSF if we have a real packet (not flushing)
        if (!endOfPackets && ovi->m_pBsfContext)
        {
            DumpError(av_bsf_send_packet(ovi->m_pBsfContext, packet));
            ret = av_bsf_receive_packet(ovi->m_pBsfContext, filteredPacket);
            if (ret < 0)
            {
                if (ret == AVERROR_EOF)
                {
                    av_packet_free(&packet);
                    av_packet_free(&filteredPacket);
                    m_HasEnded.exchange(true);
                    return nullptr;
                }
                g_Log->Error(
                             "Error receiving packet from bit stream filter: %i",
                             ret);
            }
            if (filteredPacket->size)
            {
                packetToSend = filteredPacket;
            }
            else
            {
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                continue;
            }
        }
        else if (!endOfPackets)
        {
            packetToSend = packet;
        }
        
        // Send packet to decoder (or continue flushing if endOfPackets)
        if (!endOfPackets && packetToSend)
        {
            {
                Base::CStepTimer timer("decoder avcodec_send_packet", kSlowDecodeStepMs);
                ret = avcodec_send_packet(pVideoCodecContext, packetToSend);
            }
            
            if (ret < 0)
            {
                if (ret == AVERROR_EOF)
                {
                    // Start flushing mode
                    ovi->m_ReadingTrailingFrames = true;
                    av_packet_free(&packet);
                    av_packet_free(&filteredPacket);
                    continue;
                }
                { char errTag[5] = { (char)(-ret & 0xFF), (char)((-ret >> 8) & 0xFF), (char)((-ret >> 16) & 0xFF), (char)((-ret >> 24) & 0xFF), 0 };
                  g_Log->Error("FFmpeg Error sending packet for decoding: %i:%s", ret, errTag); }
            }
        }
        
        // Try to receive a frame (works for both normal packets and flushing)
        {
            Base::CStepTimer timer("decoder avcodec_receive_frame", kSlowDecodeStepMs);
            ret = avcodec_receive_frame(pVideoCodecContext, pFrame);
        }
        
        if (ret == AVERROR(EAGAIN))
        {
            av_packet_free(&packet);
            av_packet_free(&filteredPacket);

            if (endOfPackets) {
                // If we're flushing and get EAGAIN, we're done
                m_HasEnded.exchange(true);
                return nullptr;
            }

            eagainCount++;
            if (eagainCount == 50 || eagainCount % 500 == 0) {
                auto eagainMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - readOneFrameStart).count();
                g_Log->Warning("ReadOneFrame: stuck in EAGAIN loop — count=%d elapsed=%lldms seekTarget=%lld frame=%lld",
                               eagainCount, (long long)eagainMs,
                               (long long)ovi->m_SeekTargetFrame,
                               (long long)ovi->m_CurrentFrameIndex);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        
        if (ret == AVERROR_EOF)
        {
            // Decoder is fully flushed, no more frames
            av_packet_free(&packet);
            av_packet_free(&filteredPacket);
            m_HasEnded.exchange(true);
            return nullptr;
        }
        
        if (ret < 0)
        {
            char errTag[5] = { (char)(-ret & 0xFF), (char)((-ret >> 8) & 0xFF), (char)((-ret >> 16) & 0xFF), (char)((-ret >> 24) & 0xFF), 0 };
            g_Log->Error("FFmpeg Error decoding: %s", errTag);
            av_packet_free(&packet);
            av_packet_free(&filteredPacket);
            continue;
        }
        
        // Successfully decoded a frame
        frameDecoded = 1;
        ovi->m_ActualFrameCount++;

#ifdef LINUX_GNU
        // Vulkan Video frames live in the decode device's GPU memory; copy
        // them to system RAM (NV12 for 8-bit content) for the renderer.
        if (pFrame->format == AV_PIX_FMT_VULKAN)
        {
            AVFrame* sw_frame = av_frame_alloc();
            // av_hwframe_transfer_data copies only pixel data; the props
            // carry timing and colour metadata.
            if (sw_frame && av_hwframe_transfer_data(sw_frame, pFrame, 0) == 0 &&
                av_frame_copy_props(sw_frame, pFrame) == 0)
            {
                av_frame_unref(pFrame);
                av_frame_move_ref(pFrame, sw_frame);
            }
            else
            {
                g_Log->Error("av_hwframe_transfer_data failed — dropping frame");
                av_frame_free(&sw_frame);
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                frameDecoded = 0;
                continue;
            }
            av_frame_free(&sw_frame);
        }
#endif
        
        // Update frame number - use sequential counting during flush mode
        if (ovi->m_ReadingTrailingFrames) {
            // During flushing, increment sequentially from last known position
            ovi->m_CurrentFrameIndex++;
            frameNumber = ovi->m_CurrentFrameIndex;
            g_Log->Info("Frame %d decoded from flush", (int)frameNumber);
        } else {
            // Normal mode: calculate from PTS, but validate it
            // Get the stream start time
            int64_t start_time = pFormatContext->streams[ovi->m_VideoStreamID]->start_time;
            if (start_time == AV_NOPTS_VALUE) {
                start_time = 0;
            }
            
            // PTS is in timebase units, subtract start_time and convert to seconds then to frames
            double pts_seconds = (pFrame->pts - start_time) * av_q2d(timeBase);
            int64_t calculatedFrame = (int64_t)round(pts_seconds * frameRate);
            
            // Debug logging for frame calculation
            // Use that in the future to verify if we decode what we are supposed to !
            /*g_Log->Info("Frame calculation - PTS: %lld, start_time: %lld, PTS_seconds: %.6f, FrameRate: %.2f, Calculated frame: %lld, Current index before: %lld",
                        (long long)pFrame->pts, (long long)start_time, pts_seconds, frameRate, (long long)calculatedFrame, (long long)ovi->m_CurrentFrameIndex);
            */
            
            // If this is the first frame after a seek (CurrentFrameIndex == -1), trust the PTS
            if (ovi->m_CurrentFrameIndex == -1) {
                frameNumber = calculatedFrame;
                ovi->m_CurrentFrameIndex = frameNumber;
            }
            // Ensure frame numbers are sequential when possible
            else if (calculatedFrame >= ovi->m_CurrentFrameIndex) {
                frameNumber = calculatedFrame;
                ovi->m_CurrentFrameIndex = frameNumber;
            } else {
                // PTS calculation seems wrong, use sequential counting
                ovi->m_CurrentFrameIndex++;
                frameNumber = ovi->m_CurrentFrameIndex;
            }
        }
        
        av_packet_unref(packet);
        av_packet_unref(filteredPacket);
        
        // Check if this frame meets our seek target
        if (frameDecoded != 0)
        {
            if (ovi->m_CurrentFrameIndex >= ovi->m_SeekTargetFrame)
            {
                ovi->m_SeekTargetFrame = -1;  // resume normal playback; prevents re-seek loop
                break;
            }
            else
            {
                av_frame_unref(pFrame);
                frameDecoded = 0;  // Reset so we continue looking
            }
        }
        
        av_packet_free(&packet);
        av_packet_free(&filteredPacket);
    }
    
    //	Do we have a fresh frame?
    if (frameDecoded != 0)
    {
        // g_Log->Info( "frame decoded" );
        
        // Determine whether this is a true GPU-backed hw frame or a software frame
        // (software frames arrive when hw init failed and the codec fell back).
        const bool isGPUFrame = (pFrame && (pFrame->format == AV_PIX_FMT_VIDEOTOOLBOX
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
            || pFrame->format == AV_PIX_FMT_D3D11
#endif
        ));
#ifdef LINUX_GNU
        // 8-bit 4:2:0 frames (NV12 from Vulkan Video, YUV420P from software)
        // are converted to RGB on the GPU by the renderer, so queue them as-is.
        const bool isRendererYUV = m_GPUYUVConversion && pFrame &&
            (pFrame->format == AV_PIX_FMT_NV12 ||
             pFrame->format == AV_PIX_FMT_YUV420P ||
             pFrame->format == AV_PIX_FMT_YUVJ420P);
#else
        const bool isRendererYUV = false;
#endif
        if ((USE_HW_ACCELERATION && isGPUFrame) || isRendererYUV)
        {
            const std::string frameSource = ovi ? ovi->m_Path : std::string();
            pVideoFrame = new CVideoFrame(pFrame, frameNumber,
                                          frameSource);
        }
        else
        {
            const int srcWidth = (pFrame && pFrame->width > 0) ? pFrame->width : pVideoCodecContext->width;
            const int srcHeight = (pFrame && pFrame->height > 0) ? pFrame->height : pVideoCodecContext->height;
            const AVPixelFormat srcPixelFormat =
                (pFrame && pFrame->format != AV_PIX_FMT_NONE)
                    ? static_cast<AVPixelFormat>(pFrame->format)
                    : pVideoCodecContext->pix_fmt;

            if (srcWidth <= 0 || srcHeight <= 0)
            {
                g_Log->Error("Invalid frame dimensions for scaler: %dx%d (codec: %dx%d)",
                             srcWidth, srcHeight,
                             pVideoCodecContext->width, pVideoCodecContext->height);
                av_frame_unref(pFrame);
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                return nullptr;
            }
            if (srcPixelFormat == AV_PIX_FMT_NONE)
            {
                g_Log->Error("Invalid source pixel format for scaler (frame: %d, codec: %d)",
                             pFrame ? pFrame->format : -1,
                             pVideoCodecContext->pix_fmt);
                av_frame_unref(pFrame);
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                return nullptr;
            }

            //    If the decoded video has a different resolution, delete the
            //    scaler to trigger it to be recreated.
            if (m_ScalerWidth != (uint32_t)srcWidth ||
                m_ScalerHeight != (uint32_t)srcHeight)
            {
                g_Log->Info("size doesn't match, recreating");
                
                if (m_pScaler)
                {
                    g_Log->Info("deleting m_pScalar");
                    sws_freeContext(m_pScaler);
                    m_pScaler = nullptr;
                }
            }
            //    Make sure scaler is created.
            if (m_pScaler == nullptr)
            {
                g_Log->Info("creating m_pScaler");
                
                m_pScaler = sws_getContext(
                                           srcWidth, srcHeight,
                                           srcPixelFormat, srcWidth,
                                           srcHeight, m_WantedPixelFormat,
                                           SWS_BICUBIC, nullptr, nullptr, nullptr);
                
                //    Store width & height now...
                m_ScalerWidth = static_cast<uint32_t>(srcWidth);
                m_ScalerHeight = static_cast<uint32_t>(srcHeight);
                
                if (m_pScaler == nullptr)
                {
                    g_Log->Error("scaler == null (src: %dx%d, pix_fmt: %d, wanted: %d)",
                                 srcWidth, srcHeight,
                                 srcPixelFormat,
                                 m_WantedPixelFormat);
                    av_frame_unref(pFrame);
                    av_packet_free(&packet);
                    av_packet_free(&filteredPacket);
                    return nullptr;
                }
            }
            const std::string frameSource = ovi ? ovi->m_Path : std::string();
            pVideoFrame =
            new CVideoFrame(srcWidth, srcHeight, m_WantedPixelFormat,
                            frameSource);
            AVFrame* pDest = pVideoFrame->Frame();

            if (!pDest || !pDest->data[0])
            {
                g_Log->Error("Invalid destination frame buffer for scaler (wanted: %d)",
                             m_WantedPixelFormat);
                delete pVideoFrame;
                pVideoFrame = nullptr;
                av_frame_unref(pFrame);
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                return nullptr;
            }
            
            // printf( "calling sws_scale()" );
            const int scaledLines = sws_scale(m_pScaler, pFrame->data, pFrame->linesize, 0,
                                              srcHeight, pDest->data, pDest->linesize);
            if (scaledLines <= 0)
            {
                g_Log->Error("sws_scale failed: %d (src: %dx%d, src_fmt: %d, dst_fmt: %d)",
                             scaledLines, srcWidth, srcHeight, srcPixelFormat, m_WantedPixelFormat);
                delete pVideoFrame;
                pVideoFrame = nullptr;
                av_frame_unref(pFrame);
                av_packet_free(&packet);
                av_packet_free(&filteredPacket);
                return nullptr;
            }
        }
        
        av_frame_unref(pFrame);
        
        pVideoFrame->SetMetaData_DecodeFps(ovi->m_DecodeFps);
        pVideoFrame->SetMetaData_IsSeam(ovi->m_NextIsSeam);
        pVideoFrame->SetMetaData_FrameIdx((uint32_t)ovi->m_CurrentFrameIndex);
        pVideoFrame->SetMetaData_MaxFrameIdx(ovi->m_TotalFrameCount - 1);
    }
    
    av_packet_free(&packet);
    av_packet_free(&filteredPacket);

    auto totalMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - readOneFrameStart).count();
    if (totalMs > 2000) {
        g_Log->Warning("ReadOneFrame: completed in %lldms (EAGAIN×%d) seekTarget=%lld frame=%lld",
                       (long long)totalMs, eagainCount,
                       (long long)ovi->m_SeekTargetFrame,
                       (long long)ovi->m_CurrentFrameIndex);
    }

    return pVideoFrame;
}

// MARK: Read Frames Thread
void CContentDecoder::OpenAndReadFramesThread()
{
    PlatformUtils::SetThreadName("OpenVideo");

    try
    {
        if (m_bStop.load() || m_isShuttingDown.load())
        {
            m_HasEnded.store(true);
            return;
        }

        if (m_CurrentVideoInfo->m_Path.empty() && m_Metadata.resolvePath)
        {
            m_CurrentVideoInfo->m_Path = m_Metadata.resolvePath();
            // What the server sent is only ever streamed. A link that isn't a URL would be
            // opened below as a local file, which a server must never get to name (#1008).
            if (!m_CurrentVideoInfo->m_Path.empty() && !IsURL(m_CurrentVideoInfo->m_Path))
                m_CurrentVideoInfo->m_Path.clear();
            if (m_CurrentVideoInfo->m_Path.empty())
            {
                m_OpenFailed.store(true);
                m_HasEnded.store(true);
                g_Log->Error("No streaming link for %s; can't open it",
                             m_Metadata.dreamData.uuid.c_str());
                return;
            }
            if (m_bStop.load() || m_isShuttingDown.load())
            {
                m_HasEnded.store(true);
                return;
            }
        }

        if (!Open())
        {
            m_OpenFailed.store(true);
            m_HasEnded.store(true);
            g_Log->Error("Asynchronous decoder open failed for %s",
                         m_Metadata.dreamData.uuid.c_str());
            return;
        }

        if (m_bStop.load() || m_isShuttingDown.load())
        {
            m_HasEnded.store(true);
            return;
        }

        ReadFramesThread();
    }
    catch (const std::exception& e)
    {
        m_OpenFailed.store(true);
        m_HasEnded.store(true);
        g_Log->Error("Exception while opening decoder for %s: %s",
                     m_Metadata.dreamData.uuid.c_str(), e.what());
    }
}

void CContentDecoder::ReadFramesThread()
{
    try
    {
        PlatformUtils::SetThreadName("ReadFrames");
        g_Log->Info("Main video frame reading thread started for %s", m_Metadata.dreamData.uuid.c_str());
        
        // Initialize frame counters
        m_CurrentVideoInfo->m_ActualFrameCount = 0;
        
        // Handle initial seek if specified
        if (m_CurrentVideoInfo->m_SeekTargetFrame > 0) {
            // Seeking to a specific frame - don't set CurrentFrameIndex yet
            // Let it be determined by the actual PTS of decoded frames
            m_CurrentVideoInfo->m_CurrentFrameIndex = -1;
        } else {
            // Starting from beginning
            m_CurrentVideoInfo->m_CurrentFrameIndex = 0;
            m_CurrentVideoInfo->m_SeekTargetFrame = 0;
            
            // Force a seek to beginning to ensure we get frame 0
            avformat_seek_file(m_CurrentVideoInfo->m_pFormatContext,
                               m_CurrentVideoInfo->m_VideoStreamID, 0, 0, 0, 0);
            avcodec_flush_buffers(m_CurrentVideoInfo->m_pVideoCodecContext);
        }

        // tmp
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        while (!m_HasEnded.load())
        {
            // Check for shutdown
            if (m_isShuttingDown.load()) {
                g_Log->Info("Shutdown detected in read frames thread");
                return;
            }

#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
            // If the shared D3D11 device is already lost, stop feeding the decoder.
            // Continuing to submit hw decode work after device removal only burns CPU/GPU
            // and can wedge the queueing path.
            if (m_d3d11Device && m_d3d11Device->GetDeviceRemovedReason() != S_OK)
            {
                g_Log->Warning("ReadFrames: D3D11 device lost; stopping decode thread for %s",
                               m_Metadata.dreamData.uuid.c_str());
                m_HasEnded.store(true);
                break;
            }
#endif

            this_thread::interruption_point();
            
            PROFILER_BEGIN("Main Video Decoder Frame");
            
            float skipTime = m_SkipForward.load();
            
            if (fpclassify(skipTime) != FP_ZERO)
            {
                // Get base FPS from playlist/dream metadata
                double baseFps = m_Metadata.dreamData.getFps();
                
                // Use the display frame index if available (from SkipToFrame), otherwise use decoder's index
                // The display frame index is more accurate as it represents what's actually being displayed
                int64_t currentFrame = m_CurrentVideoInfo->m_CurrentFrameIndex;
                int64_t skipTargetFrame = m_SkipToFrame.load();
                
                if (skipTargetFrame >= 0) {
                    // We have an explicit target frame from the display layer
                    m_CurrentVideoInfo->m_SeekTargetFrame = skipTargetFrame + (int64_t)(skipTime * baseFps);
                    m_SkipToFrame.store(-1);  // Reset
                } else {
                    // Fallback to using the decoder's current frame index
                    m_CurrentVideoInfo->m_SeekTargetFrame = currentFrame + (int64_t)(skipTime * baseFps);
                }
                
                m_CurrentVideoInfo->m_SeekTargetFrame =
                std::max(m_CurrentVideoInfo->m_SeekTargetFrame, (int64_t)0);

                // Ensure seek target doesn't exceed total frame count (if we have an accurate count)
                if (m_CurrentVideoInfo->m_TotalFrameCount > 0) {
                    m_CurrentVideoInfo->m_SeekTargetFrame = std::min(m_CurrentVideoInfo->m_SeekTargetFrame, (int64_t)m_CurrentVideoInfo->m_TotalFrameCount - 1);
                }
                m_SkipForward.exchange(0.f);
            }

            if (m_CurrentVideoInfo->m_SeekTargetFrame != -1)
            {
                // ── Phase 1: GPU sync + queue clear ──────────────────────────────────
                // Hold BOTH the frame-queue mutex and the D3D11 context mutex only for
                // the GPU-side work (flush + sync query + ClearQueue).  Release both
                // BEFORE the demuxer seek below so the renderer is never locked out
                // during potentially slow file/disk I/O.
                {
                    Base::CStepTimer timer("decoder seek GPU sync + ClearQueue (context lock)");
                    std::lock_guard<std::mutex> qLock(m_FrameQueueMutex);
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
                    std::lock_guard<std::recursive_mutex> d3dCtxLock(GetD3D11ImmediateContextMutex());
                    // The GPU wait only protects frames ClearQueue is about to release.
                    // A new clip's first seek (to frame 0 or the resume point) has none,
                    // and waiting for the GPU to finish the renderer's frame while holding
                    // its lock cost 16-32 ms at every dream change (client#798).
                    if (m_d3d11Device && m_FrameQueue.size() > 0)
                    {
                        ComPtr<ID3D11DeviceContext> d3dCtx;
                        m_d3d11Device->GetImmediateContext(&d3dCtx);

                        D3D11_QUERY_DESC qDesc = { D3D11_QUERY_EVENT, 0 };
                        ComPtr<ID3D11Query> syncQuery;
                        if (SUCCEEDED(m_d3d11Device->CreateQuery(&qDesc, &syncQuery)))
                        {
                            d3dCtx->Flush();
                            d3dCtx->End(syncQuery.Get());
                            BOOL done = FALSE;
                            // Not forever: a removed device answers with an error for good,
                            // and this thread holds the frame queue and the context (W28).
                            const auto giveUp = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
                            while (true)
                            {
                                const HRESULT hr = d3dCtx->GetData(syncQuery.Get(), &done, sizeof(done), 0);
                                if (hr == S_OK && done)
                                    break;
                                if (FAILED(hr) || std::chrono::steady_clock::now() >= giveUp)
                                {
                                    g_Log->Warning("Decoder: stopped waiting for the GPU before a seek (0x%08lX)",
                                                   static_cast<unsigned long>(hr));
                                    break;
                                }
                                std::this_thread::sleep_for(std::chrono::microseconds(100));
                            }
                        }
                        else
                        {
                            d3dCtx->Flush();
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        }
                    }
#endif
                    ClearQueue();
                } // ← both mutexes released here, before any disk I/O

                // ── Phase 2: demuxer seek (no mutex – pure file/parser work) ─────────
                AVRational timeBase =
                m_CurrentVideoInfo->m_pFormatContext
                ->streams[m_CurrentVideoInfo->m_VideoStreamID]
                ->time_base;
                double frameRate = av_q2d(
                                         m_CurrentVideoInfo->m_pFormatContext
                                         ->streams[m_CurrentVideoInfo->m_VideoStreamID]
                                         ->avg_frame_rate);

                int64_t targetTimestamp =
                (int64_t)(m_CurrentVideoInfo->m_SeekTargetFrame /
                          (frameRate * av_q2d(timeBase)));

                int64_t currentTimestamp =
                (int64_t)(m_CurrentVideoInfo->m_CurrentFrameIndex /
                          (frameRate * av_q2d(timeBase)));
                int seekFlags = (targetTimestamp < currentTimestamp) ? AVSEEK_FLAG_BACKWARD : 0;

                g_Log->Info("Target timestamp: %lld", targetTimestamp);
                g_Log->Info("Current timestamp: %lld", currentTimestamp);
                g_Log->Info("Seek flags: %d", seekFlags);

                int seek =
                avformat_seek_file(m_CurrentVideoInfo->m_pFormatContext,
                                   m_CurrentVideoInfo->m_VideoStreamID, 0,
                                   targetTimestamp, targetTimestamp, seekFlags);

                // ── Phase 3: codec flush (D3D11 mutex only – may touch HW state) ─────
                // FFmpeg's D3D11VA callbacks handle locking internally, but we hold the
                // mutex explicitly as an outer guard to avoid interleaving with the
                // renderer during codec-internal D3D11 cleanup.
#if defined(WIN32) || defined(_WIN32) || defined(_WIN64)
                {
                    Base::CStepTimer timer("decoder seek avcodec_flush_buffers (context lock)");
                    std::lock_guard<std::recursive_mutex> d3dCtxLock(GetD3D11ImmediateContextMutex());
                    avcodec_flush_buffers(m_CurrentVideoInfo->m_pVideoCodecContext);
                }
#else
                avcodec_flush_buffers(m_CurrentVideoInfo->m_pVideoCodecContext);
#endif
                if (m_CurrentVideoInfo->m_pBsfContext)
                    av_bsf_flush(m_CurrentVideoInfo->m_pBsfContext);

                if (seek < 0)
                {
                    g_Log->Error("Error seeking:%i", seek);
                }
                else
                {
                    // Seek successful - reset trailing frames mode so we can read from new position
                    m_CurrentVideoInfo->m_ReadingTrailingFrames = false;
                    // Reset frame index so next decoded frame trusts PTS (needed for backward seeks)
                    m_CurrentVideoInfo->m_CurrentFrameIndex = -1;
                }
            }

            // Backpressure: once queue is near full, pause decoding briefly instead of
            // continuously submitting D3D11VA work.  This avoids sustained GPU saturation
            // (3D engine pegged at 100%) and reduces TDR probability over long runs.
            if (m_CurrentVideoInfo->m_SeekTargetFrame == -1)
            {
                if (m_FrameQueue.size() >= QueueHighWater())
                {
                    PROFILER_END("Main Video Decoder Frame");
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    continue;
                }
            }

            CVideoFrame* pMainVideoFrame = ReadOneFrame();
            PROFILER_END("Main Video Decoder Frame");
            if (pMainVideoFrame)
            {
                m_FrameQueue.push(pMainVideoFrame);
            }
            else
            {
                // We've reached the end of the stream
                m_HasEnded.store(true);
                break;
            }

            m_CurrentVideoInfo->m_SeekTargetFrame = -1;
        }
        
        // Let the curl worker finish filling the cache file when we intend to keep it.
        if (m_IsStreaming && !m_Metadata.dreamData.md5.empty() && m_httpStream &&
            !m_httpStreamShared)
            m_httpStream->WaitUntilFinished();

        m_HasEnded.store(true);
        
        FinalizeCacheFile();

        g_Log->Info("Ending main video frame reading thread for %s", m_Metadata.dreamData.uuid.c_str());
    }
    catch (thread_interrupted const&)
    {
        g_Log->Info("Thread Interrupted: Ending main video frame reading thread for %s", m_Metadata.dreamData.uuid.c_str());
        // Do not finish the download in the background: skipped/seeked clips
        // abort curl (downloadAbort) and discard the partial .tmp in ~CContentDecoder.
        m_HasEnded.store(true);
    }
    catch (std::exception const& e)
    {
        g_Log->Error("Exception in read frames thread: %s", e.what());
    }
}

spCVideoFrame CContentDecoder::PopVideoFrame()
{
    std::scoped_lock l(m_FrameQueueMutex);
    CVideoFrame* tmp = nullptr;
    //g_Log->Info("FrameQueue : %d", m_FrameQueue.size());

    m_FrameQueue.pop(tmp, false);
   
    if (tmp == nullptr) {
        g_Log->Info("can't pop");
    }
    
    return spCVideoFrame{tmp};
}

bool CContentDecoder::Start(const sClipMetadata& metadata, int64_t _seekFrame,
                            bool _asyncOpen)
{
    if (m_HasStarted.load()) {
        g_Log->Info("decoder already started");
        return true;
    }
    
    m_HasStarted.exchange(true);
    
    m_Metadata = metadata;
    m_CurrentVideoInfo = std::make_unique<sOpenVideoInfo>();
    m_CurrentVideoInfo->m_Path = metadata.path;
    m_CurrentVideoInfo->m_SeekTargetFrame = _seekFrame;
    m_HasEnded.exchange(false);
    m_OpenFailed.store(false);
    m_bStop = false;

    // Remote demuxer initialization can spend seconds in curl startup,
    // avformat_open_input, or avformat_find_stream_info. Keep that work off the
    // player/render thread so the outgoing clip remains responsive. A local open
    // is short but not bounded (10-60 ms seen), which is a missed refresh or two
    // when it runs on the render thread at every preload (client#804), so
    // preloads ask for it here too. Other local opens stay synchronous, so those
    // callers still get immediate failures for missing or corrupt cache entries.
    const bool remote = IsURL(metadata.path);
    const bool resolveFirst = metadata.path.empty() && metadata.resolvePath;
    m_OpenOnDecoderThread = remote || _asyncOpen || resolveFirst;
    if (m_OpenOnDecoderThread)
    {
        if (remote)
            g_Log->Info("Opening remote decoder asynchronously for %s",
                        metadata.dreamData.uuid.c_str());
        else if (resolveFirst)
            g_Log->Info("Fetching the streaming link for %s on the decoder thread",
                        metadata.dreamData.uuid.c_str());
        m_pDecoderThread =
            new thread(bind(&CContentDecoder::OpenAndReadFramesThread, this));
    }
    else
    {
        if (!Open())
        {
            m_OpenFailed.store(true);
            m_HasEnded.store(true);
            return false;
        }
        m_pDecoderThread =
            new thread(bind(&CContentDecoder::ReadFramesThread, this));
    }
    
    return true;
}

void CContentDecoder::Stop()
{
    m_bStop = true;

    if (m_pDecoderThread)
    {
        m_pDecoderThread->interrupt();

        // If Stop() runs on the decoder thread itself (e.g. exit() invoked from
        // the SIGSEGV handler in ESScreensaverView), joining would throw
        // resource_deadlock_would_occur out of a destructor and trip terminate().
        // Detach in that case; the process is exiting anyway.
        if (m_pDecoderThread->get_id() == boost::this_thread::get_id())
        {
            m_pDecoderThread->detach();
            SAFE_DELETE(m_pDecoderThread);
        }
        else
        {
            m_pDecoderThread->join();
            SAFE_DELETE(m_pDecoderThread);
        }
    }
}

void CContentDecoder::ClearQueue(uint32_t leave)
{
    while (m_FrameQueue.size() > leave)
    {
        CVideoFrame* vf;
        
        if (m_FrameQueue.pop(vf, false, false))
        {
            delete vf;
        }
    }
}

uint32_t CContentDecoder::QueueLength()
{
    return (uint32_t)m_FrameQueue.size();
}

sOpenVideoInfo::~sOpenVideoInfo()
{
    if (m_pVideoCodecContext)
    {
        CContentDecoder::ReleaseCodecContext(m_pVideoCodecContext);
    }
    
    if (m_pFormatContext)
    {
        // A streamed open uses our own AVIOContext, which avformat_close_input leaves
        // alone (AVFMT_FLAG_CUSTOM_IO). Close() frees it; a decoder destroyed without
        // Close() leaked it and its buffer (#871, found by LeakSanitizer).
        if (m_pFormatContext->flags & AVFMT_FLAG_CUSTOM_IO)
            FreeCustomIO(m_pFormatContext->pb);
        avformat_close_input(&m_pFormatContext);
    }

    if (m_pFrame)
    {
        av_frame_free(&m_pFrame);
        m_pFrame = nullptr;
    }
    if (m_pBsfContext)
    {
        av_bsf_flush(m_pBsfContext);
        av_bsf_free(&m_pBsfContext);
    }
}
// MARK: - Stream caching
void CContentDecoder::SetCachePath(const std::string& path) {
    m_CachePath = path;
}

bool CContentDecoder::OpenCacheFile() {
    if (m_CachePath.empty()) {
        return false;
    }
    m_CacheFile = fopen(m_CachePath.c_str(), "wb");
    return m_CacheFile != nullptr;
}

void CContentDecoder::CloseCacheFile() {
    // Must hold m_CacheMutex: WriteToCache races with concurrent closes
    // (signalShutdown/abortFutures path) and would otherwise fwrite a NULL FILE*.
    std::lock_guard<std::mutex> lock(m_CacheMutex);
    if (m_CacheFile) {
        fflush(m_CacheFile);
        fclose(m_CacheFile);
        m_CacheFile = nullptr;
    }
}

void CContentDecoder::WriteToCache(const uint8_t* buf, int buf_size, int64_t position)
{
    if (!buf || buf_size <= 0)
        return;

    std::lock_guard<std::mutex> lock(m_CacheMutex);
    if (m_CacheFile) {
        // Handle position mismatches (FFmpeg may seek around)
        if (position != m_CacheWritePosition) {
            if (position > m_CacheWritePosition) {
                // Update our write position to match FFmpeg's expectation
                m_CacheWritePosition = position;
            }
        }

        fseek(m_CacheFile, m_CacheWritePosition, SEEK_SET);
        size_t written = fwrite(buf, 1, buf_size, m_CacheFile);
        
        // Check for write errors
        if (written != (size_t)buf_size) {
            g_Log->Error("Write mismatch for %s: expected %d, wrote %zu", 
                         m_Metadata.dreamData.uuid.c_str(), buf_size, written);
        }
        
        fflush(m_CacheFile);
        m_CacheWritePosition += buf_size;
    }
}

std::string CContentDecoder::GenerateCacheFileName() {
    std::string uuid = m_Metadata.dreamData.uuid;
    fs::path mp4Path = Cache::PathManager::getInstance().mp4Path();

    // Process-wide counter: thread ids are reused on macOS, and seeks briefly
    // overlap two clips of the same dream during crossfade.
    static std::atomic<uint64_t> s_tmpCounter{0};
    const uint64_t n = s_tmpCounter.fetch_add(1, std::memory_order_relaxed);

    return (mp4Path / (uuid + "_" + std::to_string(n) + ".tmp")).string();
}

std::string CContentDecoder::GetFinalFileName() const {
    std::string uuid = m_Metadata.dreamData.uuid;
    fs::path mp4Path = Cache::PathManager::getInstance().mp4Path();
    return (mp4Path / (uuid + ".mp4")).string();
}

bool CContentDecoder::IsDownloadComplete() const
{
    if (!m_IsStreaming || !m_httpStream)
        return false;

    if (!m_httpStream->Finished() || m_httpStream->Failed())
        return false;

    const int64_t totalSize = m_httpStream->Size();
    const int64_t downloaded = m_httpStream->BytesDownloaded();
    constexpr int64_t threshold = 16 * 1024;  // 16 KB threshold

    if (totalSize < 0)
        return downloaded > 0;

    return downloaded >= totalSize - threshold;
}

void CContentDecoder::FinalizeCacheFile()
{
    // Don't try to finalize during shutdown
    if (m_isShuttingDown.load()) {
        return;
    }

    if (!(m_IsStreaming && IsDownloadComplete() && !m_CachePath.empty()))
        return;

    // Release the progressive-download FILE* before rename/MD5.
    if (m_httpStream)
        m_httpStream->Stop();

    std::lock_guard<std::mutex> lock(m_CacheMutex);

    {
        // Legacy path: decoder-owned cache FILE* (unused for curl streaming).
        if (m_CacheFile) {
            fflush(m_CacheFile);
            
            // Platform-specific sync to ensure data is written to disk
#ifdef _WIN32
            int fd = _fileno(m_CacheFile);
#else
            int fd = fileno(m_CacheFile);
#endif
#ifdef __APPLE__
            // On macOS, use F_BARRIERFSYNC for proper flush
            if (fcntl(fd, F_BARRIERFSYNC) == -1) {
                g_Log->Warning("F_BARRIERFSYNC failed for %s", m_Metadata.dreamData.uuid.c_str());
            }
#elif defined(_WIN32) || defined(_WIN64)
            _commit(fd);
#else
            // On Linux/other platforms, use fsync
            fsync(fd);
#endif
            
            fclose(m_CacheFile);
            m_CacheFile = nullptr;
        }

        fs::path tmpPath(m_CachePath);
        fs::path finalPath = GetFinalFileName();

        // Only proceed with verification if we have an MD5 hash
        if (!m_Metadata.dreamData.md5.empty()) {
            // Re-open for MD5 calculation to ensure all data is written
            FILE* verifyHandle = fopen(tmpPath.string().c_str(), "rb");
            if (!verifyHandle) {
                g_Log->Error("Failed to re-open file for MD5 verification: %s", tmpPath.string().c_str());
                fs::remove(tmpPath);
                m_CachePath.clear();
                return;
            }
            fclose(verifyHandle);
            
            std::string downloadedMd5 = PlatformUtils::CalculateFileMD5(tmpPath.string());
            
            if (downloadedMd5 != m_Metadata.dreamData.md5) {
                g_Log->Error("Streaming MD5 mismatch for %s. Expected: %s, Got: %s",
                             m_Metadata.dreamData.uuid.c_str(),
                             m_Metadata.dreamData.md5.c_str(),
                             downloadedMd5.c_str());
                
                EDreamClient::ReportMD5Failure(m_Metadata.dreamData.uuid, downloadedMd5, true);
                fs::remove(tmpPath);
                m_CachePath.clear();
                return;
            }
        } else {
            // No MD5 available, don't save the file
            g_Log->Info("No md5 available for verification, discarding stream.");
            fs::remove(tmpPath);
            m_CachePath.clear();
            return;
        }
        
        try
        {
            if (fs::exists(tmpPath)) {
                // Use static mutex to ensure atomic rename operation across all threads
                std::lock_guard<std::mutex> renameLock(s_RenameMutex);

                Cache::CacheManager& cm = Cache::CacheManager::getInstance();
                // Refuse to promote a stream that started with a stale clip-snapshot
                // md5 after invalidateVideo refreshed metadata / dropped the file.
                auto currentDream = cm.getDream(m_Metadata.dreamData.uuid);
                if (!currentDream || currentDream->md5.empty() ||
                    currentDream->md5 != m_Metadata.dreamData.md5) {
                    g_Log->Info(
                        "Discarding stream finalize for %s: clip md5 stale vs cache metadata",
                        m_Metadata.dreamData.uuid.c_str());
                    fs::remove(tmpPath);
                    m_CachePath.clear();
                    return;
                }
                
                if (!fs::exists(finalPath)) {
                    fs::rename(tmpPath, finalPath);
                    g_Log->Info("Successfully renamed cache file from %s to %s", tmpPath.string().c_str(), finalPath.string().c_str());
                    m_CachePath.clear();  // Clear the cache path to indicate we've finalized
                    
                    // Now we let our cache know the file is there
                    Cache::CacheManager::DiskCachedItem newDiskItem;
                    newDiskItem.uuid = m_Metadata.dreamData.uuid;
                    newDiskItem.version = m_Metadata.dreamData.video_timestamp;
                    newDiskItem.downloadDate = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
                    newDiskItem.md5 = m_Metadata.dreamData.md5;

                    cm.addDiskCachedItem(newDiskItem);
                    // Charge the quota like a prefetch does (client#710).
                    cm.decreaseRemainingQuota(m_Metadata.dreamData.size);
                } else {
                    // A newer download may already own the path after invalidate+redownload;
                    // never resurrect this tmp as the cache entry.
                    g_Log->Info("Final file %s already exists, removing temporary file %s", 
                                finalPath.string().c_str(), tmpPath.string().c_str());
                    fs::remove(tmpPath);
                    m_CachePath.clear();
                }
            }
        }
        catch (const fs::filesystem_error& e)
        {
            g_Log->Error("Failed to rename cache file: %s", e.what());
        }
    }
}

} // namespace ContentDecoder
