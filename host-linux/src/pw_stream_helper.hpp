#pragma once
#include "mutter_backend.hpp"
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/video/format-utils.h>
#include <spa/debug/types.h>
#include <jpeglib.h>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>

namespace d2x {

struct VideoCropRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
};

inline VideoCropRect computeClampedVideoCrop(int fullW, int fullH, int rx, int ry, int rw, int rh) {
    if (fullW <= 0 || fullH <= 0) return {0, 0, 0, 0};
    int x = std::max(0, rx);
    int y = std::max(0, ry);
    if (rw <= 0 || rh <= 0 || x >= fullW || y >= fullH) {
        return {0, 0, fullW, fullH};
    }
    int w = std::min(rw, fullW - x);
    int h = std::min(rh, fullH - y);
    if (w <= 0 || h <= 0) return {0, 0, fullW, fullH};
    return {x, y, w, h};
}

struct WindowCsdInsets {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;
    int frameW = 0;
    int frameH = 0;
    int bufW = 0;
    int bufH = 0;
};

inline VideoCropRect applyCsdInsetsToVideoCrop(
    const VideoCropRect& rawCrop,
    const WindowCsdInsets& csd,
    int fullW,
    int fullH
) {
    if (rawCrop.w <= 0 || rawCrop.h <= 0) return rawCrop;
    if (csd.left <= 0 && csd.top <= 0 && csd.right <= 0 && csd.bottom <= 0) return rawCrop;
    if (csd.bufW <= 0 || csd.bufH <= 0 || csd.frameW <= 0 || csd.frameH <= 0) return rawCrop;
    if (csd.bufW <= csd.frameW && csd.bufH <= csd.frameH) return rawCrop;
    const double sx = static_cast<double>(rawCrop.w) / static_cast<double>(csd.bufW);
    const double sy = static_cast<double>(rawCrop.h) / static_cast<double>(csd.bufH);
    if (sx < 0.75 || sx > 4.5 || sy < 0.75 || sy > 4.5) return rawCrop;
    // Snap to nearest quarter-step >= 1.0 so an already-cropped frame_rect (sx < 1.0) is never misidentified as scaled buffer_rect.
    const double scale = std::max(1.0, std::round(0.5 * (sx + sy) * 4.0) / 4.0);
    const int expBufW = static_cast<int>(std::round(csd.bufW * scale));
    const int expBufH = static_cast<int>(std::round(csd.bufH * scale));
    if (std::abs(rawCrop.w - expBufW) > 4 || std::abs(rawCrop.h - expBufH) > 4) {
        return rawCrop;
    }
    const int il = static_cast<int>(std::round(csd.left * scale));
    const int it = static_cast<int>(std::round(csd.top * scale));
    const int ir = static_cast<int>(std::round(csd.right * scale));
    const int ib = static_cast<int>(std::round(csd.bottom * scale));
    const int newW = rawCrop.w - il - ir;
    const int newH = rawCrop.h - it - ib;
    if (newW < 64 || newH < 64) return rawCrop;
    return computeClampedVideoCrop(fullW, fullH, rawCrop.x + il, rawCrop.y + it, newW, newH);
}

inline std::vector<uint8_t> encodeFrameToJpeg(const RawFrame& frame, int maxW, int quality = 75) {
    if (frame.width <= 0 || frame.height <= 0 || frame.pixels.empty()) return {};
    int targetW = std::clamp(maxW > 0 ? maxW : 320, 160, 640);
    double aspect = static_cast<double>(frame.height) / std::max(1, frame.width);
    int targetH = std::max(90, static_cast<int>(std::round(targetW * aspect)));

    std::vector<uint8_t> rgb(static_cast<size_t>(targetW) * static_cast<size_t>(targetH) * 3);
    for (int ty = 0; ty < targetH; ++ty) {
        int sy = std::min(frame.height - 1, (ty * frame.height) / targetH);
        const uint8_t* srcRow = frame.pixels.data() + static_cast<size_t>(sy) * static_cast<size_t>(frame.stride);
        uint8_t* dstRow = rgb.data() + static_cast<size_t>(ty) * static_cast<size_t>(targetW) * 3;
        for (int tx = 0; tx < targetW; ++tx) {
            int sx = std::min(frame.width - 1, (tx * frame.width) / targetW);
            const uint8_t* px = srcRow + sx * 4;
            if (frame.isRgbOrder) {
                dstRow[tx * 3 + 0] = px[0];
                dstRow[tx * 3 + 1] = px[1];
                dstRow[tx * 3 + 2] = px[2];
            } else {
                dstRow[tx * 3 + 0] = px[2];
                dstRow[tx * 3 + 1] = px[1];
                dstRow[tx * 3 + 2] = px[0];
            }
        }
    }

    struct jpeg_compress_struct cinfo{};
    struct jpeg_error_mgr jerr{};
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char* memBuf = nullptr;
    unsigned long memSize = 0;
    jpeg_mem_dest(&cinfo, &memBuf, &memSize);

    cinfo.image_width = static_cast<JDIMENSION>(targetW);
    cinfo.image_height = static_cast<JDIMENSION>(targetH);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW rowPtr = rgb.data() + static_cast<size_t>(cinfo.next_scanline) * static_cast<size_t>(targetW) * 3;
        jpeg_write_scanlines(&cinfo, &rowPtr, 1);
    }
    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    std::vector<uint8_t> out;
    if (memBuf && memSize > 0) {
        out.assign(memBuf, memBuf + memSize);
    }
    if (memBuf) std::free(memBuf);
    return out;
}

struct PipeWireCaptureStream {
    uint32_t nodeId = 0;
    std::string streamObjPath;
    std::string mappingId;
    int reqWidth = 1920;
    int reqHeight = 1080;
    int reqHz = 60;
    bool isVirtual = false;

    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook streamListener{};
    spa_video_info_raw videoFormat{};
    bool hasFormat = false;

    std::mutex frameMu;
    std::condition_variable frameCv;
    RawFrame latestFrame;
    int cropX = 0;
    int cropY = 0;
    int cropW = 0;
    int cropH = 0;
    int loggedCropX = -1;
    int loggedCropY = -1;
    int loggedCropW = -1;
    int loggedCropH = -1;
    WindowCsdInsets csdInsets{};
    std::function<std::optional<WindowCsdInsets>()> refreshCsdFn;
    int lastRefreshedRawW = -1;
    int lastRefreshedRawH = -1;
    uint64_t lastCsdRefreshUs = 0;
    uint64_t nextSubId = 1;
    std::unordered_map<uint64_t, FrameCallback> subscribers;
    std::atomic<bool> streamDead{false};
    std::atomic<bool> sawStreaming{false};
    std::atomic<bool> stopping{false};
    std::atomic<uint64_t> frameCount{0};

    void setCsdInsets(const WindowCsdInsets& csd) {
        std::lock_guard<std::mutex> lk(frameMu);
        csdInsets = csd;
    }

    bool isDead() const { return streamDead.load(std::memory_order_acquire); }
    void markDead() { streamDead.store(true, std::memory_order_release); }

    ~PipeWireCaptureStream() {
        stop();
    }

    static void onStateChanged(void* userdata, enum pw_stream_state, enum pw_stream_state state, const char*) {
        auto* self = static_cast<PipeWireCaptureStream*>(userdata);
        if (state == PW_STREAM_STATE_STREAMING) {
            self->sawStreaming.store(true, std::memory_order_release);
        } else if (state == PW_STREAM_STATE_ERROR ||
                   (self->sawStreaming.load(std::memory_order_acquire) && state == PW_STREAM_STATE_UNCONNECTED)) {
            self->streamDead.store(true, std::memory_order_release);
        }
    }

    static void onParamChanged(void* userdata, uint32_t id, const struct spa_pod* param) {
        auto* self = static_cast<PipeWireCaptureStream*>(userdata);
        if (!param || id != SPA_PARAM_Format) return;
        struct spa_video_info info{};
        if (spa_format_parse(param, &info.media_type, &info.media_subtype) < 0) return;
        if (info.media_type != SPA_MEDIA_TYPE_video || info.media_subtype != SPA_MEDIA_SUBTYPE_raw) return;
        if (spa_format_video_raw_parse(param, &self->videoFormat) < 0) return;
        self->hasFormat = true;

        uint8_t paramsBuf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(paramsBuf, sizeof(paramsBuf));
        const struct spa_pod* params[2];
        params[0] = static_cast<const struct spa_pod*>(
            spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
                SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(3, 2, 8),
                SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))
            )
        );
        params[1] = static_cast<const struct spa_pod*>(
            spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
                SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoCrop),
                SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_region))
            )
        );
        pw_stream_update_params(self->stream, params, 2);
    }

    static void onProcess(void* userdata) {
        auto* self = static_cast<PipeWireCaptureStream*>(userdata);
        struct pw_buffer* b = pw_stream_dequeue_buffer(self->stream);
        if (!b) return;
        // Drain queue to newest frame if multiple queued
        while (struct pw_buffer* newer = pw_stream_dequeue_buffer(self->stream)) {
            pw_stream_queue_buffer(self->stream, b);
            b = newer;
        }

        struct spa_buffer* buf = b->buffer;
        if (self->hasFormat && buf->n_datas > 0) {
            struct spa_data* d = &buf->datas[0];
            uint32_t sz = d->chunk ? d->chunk->size : 0;
            int32_t stride = (d->chunk && d->chunk->stride > 0) ? d->chunk->stride : (static_cast<int32_t>(self->videoFormat.size.width) * 4);
            uint32_t offset = d->chunk ? d->chunk->offset : 0;

            const uint8_t* srcPtr = nullptr;
            void* mapped = MAP_FAILED;
            size_t mapLen = 0;

            if (d->data && sz > 0) {
                srcPtr = static_cast<const uint8_t*>(d->data) + offset;
            } else if ((d->type == SPA_DATA_MemFd || d->type == SPA_DATA_DmaBuf) && d->fd >= 0 && d->maxsize > 0 && sz > 0) {
                mapLen = d->maxsize;
                mapped = ::mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, static_cast<int>(d->fd), 0);
                if (mapped != MAP_FAILED && offset + sz <= mapLen) {
                    srcPtr = static_cast<const uint8_t*>(mapped) + offset;
                }
            }

            int fullW = static_cast<int>(self->videoFormat.size.width);
            int fullH = static_cast<int>(self->videoFormat.size.height);
            if (srcPtr && fullW > 0 && fullH > 0 && stride >= fullW * 4) {
                size_t needed = static_cast<size_t>(stride) * static_cast<size_t>(fullH);
                if (sz >= needed || (mapLen >= offset + needed)) {
                    VideoCropRect rawCr{0, 0, fullW, fullH};
                    if (auto* cropMeta = static_cast<struct spa_meta_region*>(
                            spa_buffer_find_meta_data(buf, SPA_META_VideoCrop, sizeof(struct spa_meta_region)))) {
                        if (spa_meta_region_is_valid(cropMeta) &&
                            cropMeta->region.size.width > 0 && cropMeta->region.size.height > 0) {
                            rawCr = computeClampedVideoCrop(
                                fullW, fullH,
                                cropMeta->region.position.x,
                                cropMeta->region.position.y,
                                static_cast<int>(cropMeta->region.size.width),
                                static_cast<int>(cropMeta->region.size.height)
                            );
                        }
                    }

                    WindowCsdInsets csd{};
                    bool needCsdRefresh = false;
                    {
                        std::lock_guard<std::mutex> lk(self->frameMu);
                        csd = self->csdInsets;
                        if (self->refreshCsdFn && !self->stopping.load(std::memory_order_acquire) &&
                            (rawCr.w != self->lastRefreshedRawW || rawCr.h != self->lastRefreshedRawH)) {
                            const uint64_t nowUs = monotonicUs();
                            if (nowUs - self->lastCsdRefreshUs >= 30000ULL) {
                                self->lastCsdRefreshUs = nowUs;
                                needCsdRefresh = true;
                            }
                        }
                    }
                    if (needCsdRefresh) {
                        auto fresh = self->refreshCsdFn();
                        if (fresh) {
                            csd = *fresh;
                            std::lock_guard<std::mutex> lk(self->frameMu);
                            self->csdInsets = *fresh;
                            auto matchesAtQuarterScale = [&](int targetW, int targetH) -> bool {
                                if (targetW <= 0 || targetH <= 0) return false;
                                const double sx = static_cast<double>(rawCr.w) / static_cast<double>(targetW);
                                const double sy = static_cast<double>(rawCr.h) / static_cast<double>(targetH);
                                const double scale = std::max(1.0, std::round(0.5 * (sx + sy) * 4.0) / 4.0);
                                const int expW = static_cast<int>(std::round(targetW * scale));
                                const int expH = static_cast<int>(std::round(targetH * scale));
                                return std::abs(rawCr.w - expW) <= 6 && std::abs(rawCr.h - expH) <= 6;
                            };
                            if (matchesAtQuarterScale(fresh->bufW, fresh->bufH) ||
                                matchesAtQuarterScale(fresh->frameW, fresh->frameH)) {
                                self->lastRefreshedRawW = rawCr.w;
                                self->lastRefreshedRawH = rawCr.h;
                            }
                        }
                    }
                    VideoCropRect cr = applyCsdInsetsToVideoCrop(rawCr, csd, fullW, fullH);

                    const bool isCropped = (cr.x != 0 || cr.y != 0 || cr.w != fullW || cr.h != fullH);
                    RawFrame frame;
                    frame.width = cr.w;
                    frame.height = cr.h;
                    frame.isRgbOrder = (self->videoFormat.format == SPA_VIDEO_FORMAT_RGBx ||
                                        self->videoFormat.format == SPA_VIDEO_FORMAT_RGBA);
                    frame.timestampUs = monotonicUs();
                    if (isCropped) {
                        frame.stride = cr.w * 4;
                        frame.pixels.resize(static_cast<size_t>(frame.stride) * static_cast<size_t>(cr.h));
                        const size_t rowBytes = static_cast<size_t>(cr.w) * 4;
                        for (int row = 0; row < cr.h; ++row) {
                            const uint8_t* sRow = srcPtr + static_cast<size_t>(cr.y + row) * static_cast<size_t>(stride) + static_cast<size_t>(cr.x) * 4;
                            uint8_t* dRow = frame.pixels.data() + static_cast<size_t>(row) * rowBytes;
                            std::memcpy(dRow, sRow, rowBytes);
                        }
                    } else {
                        frame.stride = stride;
                        frame.pixels.assign(srcPtr, srcPtr + needed);
                    }

                    bool shouldLogCrop = false;
                    std::vector<FrameCallback> cbs;
                    {
                        std::lock_guard<std::mutex> lk(self->frameMu);
                        self->latestFrame = frame;
                        self->cropX = cr.x;
                        self->cropY = cr.y;
                        self->cropW = cr.w;
                        self->cropH = cr.h;
                        if (isCropped && (cr.x != self->loggedCropX || cr.y != self->loggedCropY ||
                                          cr.w != self->loggedCropW || cr.h != self->loggedCropH)) {
                            self->loggedCropX = cr.x;
                            self->loggedCropY = cr.y;
                            self->loggedCropW = cr.w;
                            self->loggedCropH = cr.h;
                            shouldLogCrop = true;
                        }
                        for (const auto& kv : self->subscribers) cbs.push_back(kv.second);
                    }
                    if (shouldLogCrop) {
                        HostLogger::shared().info(
                            "[pw] VideoCrop node=" + std::to_string(self->nodeId) +
                            " full=" + std::to_string(fullW) + "x" + std::to_string(fullH) +
                            " crop=" + std::to_string(cr.x) + "," + std::to_string(cr.y) +
                            " " + std::to_string(cr.w) + "x" + std::to_string(cr.h)
                        );
                    }
                    self->frameCount.fetch_add(1, std::memory_order_relaxed);
                    self->frameCv.notify_all();
                    for (const auto& cb : cbs) cb(frame);
                }
            }

            if (mapped != MAP_FAILED) {
                ::munmap(mapped, mapLen);
            }
        }
        pw_stream_queue_buffer(self->stream, b);
    }

    bool start() {
        static std::once_flag pwOnce;
        std::call_once(pwOnce, []() { pw_init(nullptr, nullptr); });

        loop = pw_thread_loop_new("d2x-pw", nullptr);
        if (!loop) return false;
        context = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
        if (!context) return false;
        if (pw_thread_loop_start(loop) < 0) return false;

        pw_thread_loop_lock(loop);
        core = pw_context_connect(context, nullptr, 0);
        if (!core) {
            pw_thread_loop_unlock(loop);
            return false;
        }

        static const struct pw_stream_events events = {
            .version = PW_VERSION_STREAM_EVENTS,
            .state_changed = &PipeWireCaptureStream::onStateChanged,
            .param_changed = &PipeWireCaptureStream::onParamChanged,
            .process = &PipeWireCaptureStream::onProcess,
        };

        pw_properties* props = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Video",
            PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_MEDIA_ROLE, "Screen",
            nullptr
        );
        stream = pw_stream_new(core, "desk2xr-capture", props);
        if (!stream) {
            pw_thread_loop_unlock(loop);
            return false;
        }
        pw_stream_add_listener(stream, &streamListener, &events, this);

        uint8_t buf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        struct spa_rectangle defRect = SPA_RECTANGLE(static_cast<uint32_t>(reqWidth), static_cast<uint32_t>(reqHeight));
        struct spa_rectangle minRect = isVirtual ? defRect : SPA_RECTANGLE(64, 64);
        struct spa_rectangle maxRect = isVirtual ? defRect : SPA_RECTANGLE(4096, 2560);
        struct spa_fraction defFps = SPA_FRACTION(static_cast<uint32_t>(std::clamp(reqHz, 15, 120)), 1);
        struct spa_fraction minFps = SPA_FRACTION(0, 1);
        struct spa_fraction maxFps = SPA_FRACTION(120, 1);

        const struct spa_pod* params[1];
        params[0] = static_cast<const struct spa_pod*>(
            spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
                    5,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRx,
                    SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_RGBx,
                    SPA_VIDEO_FORMAT_RGBA
                ),
                SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&defRect, &minRect, &maxRect),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defFps, &minFps, &maxFps)
            )
        );

        int rc = pw_stream_connect(
            stream,
            PW_DIRECTION_INPUT,
            nodeId,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
            params,
            1
        );
        pw_thread_loop_unlock(loop);
        return rc >= 0;
    }

    // Renegotiate a fixed size on a live virtual stream (Mutter resizes the virtual monitor in place)
    bool renegotiate(int w, int h, int hz) {
        if (!loop || !stream) return false;
        reqWidth = w;
        reqHeight = h;
        reqHz = hz;
        uint8_t buf[1024];
        struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof(buf));
        struct spa_rectangle rect = SPA_RECTANGLE(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
        struct spa_fraction defFps = SPA_FRACTION(static_cast<uint32_t>(std::clamp(hz, 15, 120)), 1);
        struct spa_fraction minFps = SPA_FRACTION(0, 1);
        struct spa_fraction maxFps = SPA_FRACTION(120, 1);
        const struct spa_pod* params[1];
        params[0] = static_cast<const struct spa_pod*>(
            spa_pod_builder_add_object(
                &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
                SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
                SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(
                    5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                    SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
                SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&rect),
                SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&defFps, &minFps, &maxFps)
            )
        );
        pw_thread_loop_lock(loop);
        int rc = pw_stream_update_params(stream, params, 1);
        pw_thread_loop_unlock(loop);
        return rc >= 0;
    }

    void stop() {
        stopping.store(true, std::memory_order_release);
        if (loop) {
            pw_thread_loop_lock(loop);
            if (stream) {
                pw_stream_disconnect(stream);
                pw_stream_destroy(stream);
                stream = nullptr;
            }
            if (core) {
                pw_core_disconnect(core);
                core = nullptr;
            }
            pw_thread_loop_unlock(loop);
            pw_thread_loop_stop(loop);
        }
        if (context) {
            pw_context_destroy(context);
            context = nullptr;
        }
        if (loop) {
            pw_thread_loop_destroy(loop);
            loop = nullptr;
        }
    }
};

} // namespace d2x
