// GPU frame path for farpoint-host (M3): dma-buf -> VAAPI surface -> video processor (RGB -> NV12,
// on the GPU) -> h264_vaapi. No CPU readback.
//
//   GpuEncoder enc;
//   enc.open("/dev/dri/renderD128", width, height, bitrate);
//   AVFrame* nv12 = enc.convert(desc);     // import + convert; the dma-buf may be released after this
//   enc.encode(nv12, pts_ms, keyframe, on_packet);
//
// convert() finishes (vaSyncSurface) before returning, so the caller can hand the source buffer back
// to farpoint-drm immediately: the GPU copy is the "copy out quickly" step of the handoff contract.
// Imported source surfaces are cached by dma-buf identity (inode), so a buffer the compositor cycles
// through is imported and GPU-mapped once, not every frame.
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
}

#include <drm_fourcc.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drmcommon.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <list>
#include <string>

namespace fp {

struct DmabufDesc {          // one single-plane RGB buffer
    int fd = -1;
    uint32_t width = 0, height = 0, fourcc = 0, pitch = 0, offset = 0;
    uint64_t modifier = DRM_FORMAT_MOD_LINEAR;
};

class GpuEncoder {
public:
    ~GpuEncoder() { close(); }

    bool open(const std::string& render_node, uint32_t w, uint32_t h, int bitrate_mbps, std::string* err) {
        close();
        width_ = w;
        height_ = h;
        if (av_hwdevice_ctx_create(&device_, AV_HWDEVICE_TYPE_VAAPI, render_node.c_str(), nullptr, 0) < 0)
            return fail(err, "VAAPI device " + render_node);
        dpy_ = static_cast<AVVAAPIDeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(device_->data)->hwctx)->display;
        vendor_ = vaQueryVendorString(dpy_);

        frames_ = av_hwframe_ctx_alloc(device_);
        auto* fc = reinterpret_cast<AVHWFramesContext*>(frames_->data);
        fc->format = AV_PIX_FMT_VAAPI;
        fc->sw_format = AV_PIX_FMT_NV12;
        fc->width = int(w);
        fc->height = int(h);
        fc->initial_pool_size = 16;   // staged + encoder references + in flight
        if (av_hwframe_ctx_init(frames_) < 0) return fail(err, "NV12 surface pool");

        if (vaCreateConfig(dpy_, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &vpp_cfg_) != VA_STATUS_SUCCESS ||
            vaCreateContext(dpy_, vpp_cfg_, int(w), int(h), VA_PROGRESSIVE, nullptr, 0, &vpp_ctx_) != VA_STATUS_SUCCESS)
            return fail(err, "VAAPI video processor");

        const AVCodec* codec = avcodec_find_encoder_by_name("h264_vaapi");
        if (!codec) return fail(err, "h264_vaapi encoder not in this FFmpeg");
        enc_ = avcodec_alloc_context3(codec);
        enc_->width = int(w);
        enc_->height = int(h);
        enc_->time_base = {1, 1000};
        enc_->framerate = {60, 1};
        enc_->pix_fmt = AV_PIX_FMT_VAAPI;
        enc_->hw_frames_ctx = av_buffer_ref(frames_);
        enc_->bit_rate = int64_t(bitrate_mbps) * 1000000;
        enc_->rc_max_rate = enc_->bit_rate;
        enc_->rc_buffer_size = int(enc_->bit_rate / 60 * 2);   // ~2 frames: low latency
        enc_->gop_size = 600;
        enc_->max_b_frames = 0;
        enc_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        av_opt_set(enc_->priv_data, "async_depth", "1", 0);     // no pipelining: one frame in, one out
        av_opt_set(enc_->priv_data, "rc_mode", "CBR", 0);
        av_opt_set(enc_->priv_data, "aud", "1", 0);
        av_opt_set(enc_->priv_data, "profile", "high", 0);
        if (avcodec_open2(enc_, codec, nullptr) < 0) return fail(err, "open h264_vaapi");
        pkt_ = av_packet_alloc();
        return true;
    }

    void close() {
        for (auto& [k, surf] : src_cache_) vaDestroySurfaces(dpy_, &surf, 1);
        src_cache_.clear();
        if (pkt_) av_packet_free(&pkt_);
        if (enc_) avcodec_free_context(&enc_);
        if (vpp_ctx_ != VA_INVALID_ID) { vaDestroyContext(dpy_, vpp_ctx_); vpp_ctx_ = VA_INVALID_ID; }
        if (vpp_cfg_ != VA_INVALID_ID) { vaDestroyConfig(dpy_, vpp_cfg_); vpp_cfg_ = VA_INVALID_ID; }
        if (frames_) av_buffer_unref(&frames_);
        if (device_) av_buffer_unref(&device_);
        dpy_ = nullptr;
    }

    struct ConvertTiming { double import_ms = 0, submit_ms = 0, sync_ms = 0; bool source_cached = false; };

    // Imports the RGB dma-buf and converts it into a fresh NV12 surface (caller owns the AVFrame).
    AVFrame* convert(const DmabufDesc& d, std::string* err, ConvertTiming* timing = nullptr) {
        auto ms_since = [](const std::chrono::steady_clock::time_point& t) {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        };
        auto t0 = std::chrono::steady_clock::now();
        uint32_t va_fourcc = 0;
        switch (d.fourcc) {
        case DRM_FORMAT_XRGB8888: va_fourcc = VA_FOURCC_BGRX; break;   // byte order B,G,R,X
        case DRM_FORMAT_ARGB8888: va_fourcc = VA_FOURCC_BGRA; break;
        case DRM_FORMAT_XBGR8888: va_fourcc = VA_FOURCC_RGBX; break;
        case DRM_FORMAT_ABGR8888: va_fourcc = VA_FOURCC_RGBA; break;
        default: fail(err, "unsupported fourcc"); return nullptr;
        }
        VADRMPRIMESurfaceDescriptor pd{};
        pd.fourcc = va_fourcc;
        pd.width = d.width;
        pd.height = d.height;
        pd.num_objects = 1;
        pd.objects[0].fd = d.fd;
        pd.objects[0].size = uint32_t(d.offset + uint64_t(d.pitch) * d.height);
        pd.objects[0].drm_format_modifier = d.modifier == DRM_FORMAT_MOD_INVALID ? DRM_FORMAT_MOD_LINEAR : d.modifier;
        pd.num_layers = 1;
        pd.layers[0].drm_format = d.fourcc;
        pd.layers[0].num_planes = 1;
        pd.layers[0].object_index[0] = 0;
        pd.layers[0].offset[0] = d.offset;
        pd.layers[0].pitch[0] = d.pitch;
        VASurfaceAttrib attrs[2] = {};
        attrs[0].type = VASurfaceAttribMemoryType;
        attrs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[0].value.type = VAGenericValueTypeInteger;
        attrs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        attrs[1].type = VASurfaceAttribExternalBufferDescriptor;
        attrs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        attrs[1].value.type = VAGenericValueTypePointer;
        attrs[1].value.value.p = &pd;
        // The same dma-buf (same inode) comes back every few frames when the driver exports each buffer
        // once: reuse its imported surface, so the GPU mapping of the source isn't rebuilt per frame.
        struct stat sb{};
        SrcKey key{};
        bool keyed = fstat(d.fd, &sb) == 0;
        if (keyed) key = SrcKey{uint64_t(sb.st_dev), uint64_t(sb.st_ino), d.width, d.height, d.pitch, d.offset, d.fourcc, d.modifier};
        VASurfaceID src = VA_INVALID_SURFACE;
        for (auto it = src_cache_.begin(); keyed && it != src_cache_.end(); ++it)
            if (it->first == key) {
                src = it->second;
                src_cache_.splice(src_cache_.begin(), src_cache_, it);   // most recent first
                cache_hits_++;
                if (timing) timing->source_cached = true;
                break;
            }
        if (src == VA_INVALID_SURFACE) {
            VAStatus st = vaCreateSurfaces(dpy_, VA_RT_FORMAT_RGB32, d.width, d.height, &src, 1, attrs, 2);
            if (st != VA_STATUS_SUCCESS) {
                fail(err, std::string("import dma-buf: ") + vaErrorStr(st));
                return nullptr;
            }
            cache_misses_++;
            if (keyed) {
                src_cache_.push_front({key, src});
                if (src_cache_.size() > kSrcCache) {
                    vaDestroySurfaces(dpy_, &src_cache_.back().second, 1);
                    src_cache_.pop_back();
                }
            }
        }
        const bool cached = keyed;   // owned by the cache (destroyed on eviction/close), else destroyed below
        if (timing) timing->import_ms = ms_since(t0);
        auto t1 = std::chrono::steady_clock::now();
        AVFrame* out = av_frame_alloc();
        if (av_hwframe_get_buffer(frames_, out, 0) < 0) {
            if (!cached) vaDestroySurfaces(dpy_, &src, 1);
            av_frame_free(&out);
            fail(err, "no free NV12 surface");
            return nullptr;
        }
        VASurfaceID dst = VASurfaceID(reinterpret_cast<uintptr_t>(out->data[3]));
        VAProcPipelineParameterBuffer pp{};
        pp.surface = src;
        pp.surface_color_standard = VAProcColorStandardBT709;
        pp.output_color_standard = VAProcColorStandardBT709;
        VABufferID pb = VA_INVALID_ID;
        bool ok = vaCreateBuffer(dpy_, vpp_ctx_, VAProcPipelineParameterBufferType, sizeof pp, 1, &pp, &pb) ==
                      VA_STATUS_SUCCESS &&
                  vaBeginPicture(dpy_, vpp_ctx_, dst) == VA_STATUS_SUCCESS &&
                  vaRenderPicture(dpy_, vpp_ctx_, &pb, 1) == VA_STATUS_SUCCESS &&
                  vaEndPicture(dpy_, vpp_ctx_) == VA_STATUS_SUCCESS;
        if (timing) timing->submit_ms = ms_since(t1);
        auto t2 = std::chrono::steady_clock::now();
        ok = ok && vaSyncSurface(dpy_, dst) == VA_STATUS_SUCCESS;   // done reading src: it can be released
        if (timing) timing->sync_ms = ms_since(t2);
        if (pb != VA_INVALID_ID) vaDestroyBuffer(dpy_, pb);
        if (!cached) vaDestroySurfaces(dpy_, &src, 1);
        if (!ok) { av_frame_free(&out); fail(err, "video processor RGB->NV12"); return nullptr; }
        return out;
    }

    // Encodes one NV12 frame; on_packet gets each access unit (data, size, keyframe).
    bool encode(AVFrame* nv12, int64_t pts_ms, bool keyframe,
                const std::function<void(const uint8_t*, size_t, bool)>& on_packet) {
        nv12->pts = pts_ms;
        nv12->pict_type = keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;   // I forces an IDR in vaapi_encode
        if (avcodec_send_frame(enc_, nv12) < 0) return false;
        while (avcodec_receive_packet(enc_, pkt_) == 0) {
            on_packet(pkt_->data, size_t(pkt_->size), pkt_->flags & AV_PKT_FLAG_KEY);
            av_packet_unref(pkt_);
        }
        return true;
    }

    const std::string& vendor() const { return vendor_; }
    uint64_t source_cache_hits() const { return cache_hits_; }
    uint64_t source_cache_misses() const { return cache_misses_; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }

private:
    static bool fail(std::string* err, const std::string& what) {
        if (err) *err = what;
        return false;
    }
    struct SrcKey {
        uint64_t dev, ino;
        uint32_t w, h, pitch, offset, fourcc;
        uint64_t modifier;
        bool operator==(const SrcKey&) const = default;
    };
    static constexpr size_t kSrcCache = 8;   // a compositor swapchain is 2-4 buffers
    std::list<std::pair<SrcKey, VASurfaceID>> src_cache_;
    uint64_t cache_hits_ = 0, cache_misses_ = 0;
    AVBufferRef* device_ = nullptr;
    AVBufferRef* frames_ = nullptr;
    VADisplay dpy_ = nullptr;
    VAConfigID vpp_cfg_ = VA_INVALID_ID;
    VAContextID vpp_ctx_ = VA_INVALID_ID;
    AVCodecContext* enc_ = nullptr;
    AVPacket* pkt_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    std::string vendor_;
};

}  // namespace fp
