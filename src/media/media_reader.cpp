#include "vglyph/media_reader.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "checked_math.hpp"
#include "ffmpeg_error.hpp"
#include "ffmpeg_raii.hpp"
#include "vglyph/convert.hpp"

namespace vglyph {

namespace {

constexpr AVRational kMicros{1, 1'000'000};

// SPEC section 5.3 caps on a source frame.
[[nodiscard]] Status check_source_size(int width, int height) {
    if (width <= 0 || height <= 0) {
        return make_error(ErrorCode::LimitExceeded, "source dimensions must be positive");
    }
    const auto w = static_cast<std::uint32_t>(width);
    const auto h = static_cast<std::uint32_t>(height);
    std::uint64_t pixels = 0;
    if (w > kMaxSourceDim || h > kMaxSourceDim || !checked_mul(w, h, pixels) ||
        pixels > kMaxSourcePixels) {
        return make_error(ErrorCode::LimitExceeded,
                          "source is " + std::to_string(w) + "x" + std::to_string(h) +
                              ", over the " + std::to_string(kMaxSourceDim) + " per axis / " +
                              std::to_string(kMaxSourcePixels) + " pixel cap");
    }
    return Status::success();
}

// Failures that mean "this is not something we can read", as opposed to I/O.
[[nodiscard]] ErrorCode open_error_code(int averr) noexcept {
    const bool unsupported = averr == AVERROR_INVALIDDATA || averr == AVERROR_STREAM_NOT_FOUND ||
                             averr == AVERROR_DEMUXER_NOT_FOUND ||
                             averr == AVERROR_DECODER_NOT_FOUND;
    return unsupported ? ErrorCode::UnsupportedFormat : ErrorCode::IoError;
}

[[nodiscard]] MediaKind classify(std::string_view demuxer) noexcept {
    if (demuxer == "gif" || demuxer == "apng") {
        return MediaKind::AnimatedImage;
    }
    if (demuxer == "image2" || demuxer.ends_with("_pipe")) {
        return MediaKind::Image;
    }
    return MediaKind::Video;
}

[[nodiscard]] bool valid_rate(AVRational r) noexcept { return r.num > 0 && r.den > 0; }

constexpr std::int64_t kNoSkip = std::numeric_limits<std::int64_t>::min();

// A demuxer seek that lands where it cannot be used (past the target, or in the
// middle of a group of pictures) is repeated this far before the target, one
// step after another, before the file is reopened. 12 s covers the default x264
// keyframe interval (250 frames) down to about 21 frames per second.
constexpr std::array<std::int64_t, 2> kSeekBackoffUs{1'000'000, 12'000'000};

// Browsers show a GIF delay of 10 ms or less (a legacy quirk: authors meant
// "as fast as possible") as 100 ms; SPEC 5.2 asks for the same.
constexpr std::int64_t kGifMaxQuirkDelayUs = 10'000;
constexpr std::int64_t kGifDefaultDelayUs = 100'000;

[[nodiscard]] bool is_frame_time(std::int64_t us) noexcept {
    return us >= -kMaxFrameTimeUs && us <= kMaxFrameTimeUs;
}

[[nodiscard]] Error frame_time_out_of_range() {
    return make_error(ErrorCode::DecodeError, "frame timestamp is out of range");
}

// Added to every swscale flag set. Without it the x86 same-size yuv -> RGB
// converters leave the last columns unwritten for some widths and write up to
// 60 bytes past a tightly packed destination, which `rgb24` and `rgba` are.
constexpr int kSwsExact = SWS_ACCURATE_RND;

// Blends straight (non-premultiplied) RGBA pixels over `bg`, in place. Only the
// color bytes change; the alpha byte is left for the RGB0 reader to ignore.
void blend_over(std::uint8_t* rgba, std::size_t pixels, Rgb bg) noexcept {
    const std::array<int, 3> back{bg.r, bg.g, bg.b};
    for (std::size_t i = 0; i < pixels; ++i) {
        std::uint8_t* p = rgba + i * 4;
        const int alpha = p[3];
        if (alpha == 255) {
            continue;
        }
        for (std::size_t c = 0; c < 3; ++c) {
            p[c] = static_cast<std::uint8_t>((p[c] * alpha + back[c] * (255 - alpha) + 127) / 255);
        }
    }
}

// What became of a decoded frame.
enum class Emitted {
    Frame,      // scaled into the caller's frame
    Skipped,    // ends at or before the seek target
    Mislanded,  // the first frame after a demuxer seek shows that the seek cannot be used
};

}  // namespace

struct MediaReader::Impl {
    std::filesystem::path path;            // kept to reopen the file when a seek cannot be done
    ffmpeg::FormatCtx fmt;
    ffmpeg::CodecCtx dec;
    ffmpeg::FramePtr frame;
    ffmpeg::PacketPtr pkt;
    ffmpeg::SwsPtr sws;                    // source -> RGB24, or -> RGBA for an alpha source
    ffmpeg::SwsPtr sws_alpha;              // composited RGBA (as RGB0) -> RGB24 at the target size
    std::vector<std::uint8_t> rgba;        // alpha source at source size; resized only when that changes
    MediaInfo info;
    int video_index = -1;
    AVRational time_base{1, 1};
    std::int64_t start_ts = 0;             // stream start, in time_base units
    std::int64_t fallback_duration_us = 0; // 1 / frame rate, for frames without a duration
    std::int64_t next_pts_us = 0;          // end of the previous frame
    bool is_gif = false;                   // frame times come from the clamped delays, not the demuxer
    bool draining = false;                 // the decoder was told the input ended
    std::int64_t skip_before_us = kNoSkip; // after a seek: drop frames ending at or before this
    bool seek_unverified = false;          // a demuxer seek has not led to a usable frame yet
    std::size_t seek_retry = 0;            // steps of kSeekBackoffUs used since the last seek_us
    std::int64_t seek_position_us = 0;     // where the demuxer was last asked to seek

    [[nodiscard]] Status open(const std::filesystem::path& file);
    [[nodiscard]] Result<ReadStatus> read_frame(std::uint32_t width, std::uint32_t height,
                                                VideoFrame& out, Rgb background);
    [[nodiscard]] Status seek_us(std::int64_t target_us);

private:
    [[nodiscard]] std::int64_t to_us(std::int64_t ts) const noexcept {
        return av_rescale_q(ts, time_base, kMicros);
    }
    // Scales the decoded frame into `out`, unless a seek rules it out.
    [[nodiscard]] Result<Emitted> emit_frame(std::uint32_t width, std::uint32_t height,
                                             std::uint64_t bytes, VideoFrame& out, Rgb background);
    // Seeks the demuxer to the keyframe at or before `position_us` and flushes the decoder.
    // False: the demuxer cannot seek there. An error: `position_us` is out of range.
    [[nodiscard]] Result<bool> seek_demuxer(std::int64_t position_us);
    // Called when the seek in progress cannot be used: seeks further back, or when
    // kSeekBackoffUs has run out, reopens the file. `skip_before_us` stays the target.
    [[nodiscard]] Status retry_seek();
    // Reopens the file, so that reading decodes forward from its first frame to `target_us`.
    [[nodiscard]] Status reopen_for(std::int64_t target_us);
    // Converts the current frame to RGBA at its own size into `rgba` and blends it over `background`.
    [[nodiscard]] Status flatten_alpha(Rgb background);
};

Status MediaReader::Impl::open(const std::filesystem::path& file) {
    path = file;
    const std::u8string u8 = file.u8string();
    // Without "file:", FFmpeg reads "a:b.png" or "http://..." as a protocol URL.
    const std::string name =
        "file:" + std::string(reinterpret_cast<const char*>(u8.data()), u8.size());

    // GIF delays are in centiseconds; FFmpeg replaces a 0 cs delay with
    // default_delay (100 ms) but passes 1 cs through, so emit_frame clamps
    // the rest. Other demuxers ignore the option.
    AVDictionary* raw_opts = nullptr;
    int rc = av_dict_set(&raw_opts, "min_delay", "1", 0);
    if (rc < 0) {
        const ffmpeg::DictPtr cleanup(raw_opts);
        return ffmpeg_error(ErrorCode::InternalError, "av_dict_set", rc);
    }
    // Local files only (SPEC 1.3): demuxers that open further URLs get the same limit.
    rc = av_dict_set(&raw_opts, "protocol_whitelist", "file", 0);
    if (rc < 0) {
        const ffmpeg::DictPtr cleanup(raw_opts);
        return ffmpeg_error(ErrorCode::InternalError, "av_dict_set", rc);
    }
    // One file per path: image2 would read "a%d.png" as a numbered sequence.
    rc = av_dict_set(&raw_opts, "pattern_type", "none", 0);
    if (rc < 0) {
        const ffmpeg::DictPtr cleanup(raw_opts);
        return ffmpeg_error(ErrorCode::InternalError, "av_dict_set", rc);
    }
    AVFormatContext* raw_fmt = nullptr;
    rc = avformat_open_input(&raw_fmt, name.c_str(), nullptr, &raw_opts);
    const ffmpeg::DictPtr leftover_opts(raw_opts);
    if (rc < 0) {
        return ffmpeg_error(open_error_code(rc), "avformat_open_input", rc);
    }
    fmt.reset(raw_fmt);

    rc = avformat_find_stream_info(fmt.get(), nullptr);
    if (rc < 0) {
        return ffmpeg_error(open_error_code(rc), "avformat_find_stream_info", rc);
    }

    const AVCodec* codec = nullptr;
    video_index = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (video_index < 0) {
        return ffmpeg_error(ErrorCode::UnsupportedFormat, "no decodable video stream", video_index);
    }
    const AVStream* stream = fmt->streams[video_index];
    const AVCodecParameters* par = stream->codecpar;
    if (Status size = check_source_size(par->width, par->height); !size.ok()) {
        return size;
    }

    info.media_kind = classify(fmt->iformat->name);
    is_gif = std::string_view(fmt->iformat->name) == "gif";
    info.src_width = static_cast<std::uint32_t>(par->width);
    info.src_height = static_cast<std::uint32_t>(par->height);
    const char* pix_name = av_get_pix_fmt_name(static_cast<AVPixelFormat>(par->format));
    info.pixel_format_name = pix_name != nullptr ? pix_name : "unknown";
    info.codec_name = avcodec_get_name(par->codec_id);

    time_base = stream->time_base;
    start_ts = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    if (info.media_kind != MediaKind::Image) {
        const AVRational rate = valid_rate(stream->avg_frame_rate) ? stream->avg_frame_rate
                                                                   : stream->r_frame_rate;
        if (valid_rate(rate)) {
            info.avg_fps = av_q2d(rate);
            fallback_duration_us = av_rescale_q(1, av_inv_q(rate), kMicros);
        }
        // shortcut: avg_fps and duration_us come from the container, so a GIF with
        // 10 ms delays reports 100 fps and a duration 10x too short; the real
        // values need a scan of every frame, upgrade if a front end shows them.
        if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0) {
            info.duration_us = fmt->duration;
        }
    }

    // Audio is never decoded in v1; remember where it is for a later passthrough.
    const int audio_index = av_find_best_stream(fmt.get(), AVMEDIA_TYPE_AUDIO, -1, video_index,
                                                nullptr, 0);
    info.has_audio = audio_index >= 0;
    info.audio_stream_index = audio_index >= 0 ? audio_index : -1;

    dec.reset(avcodec_alloc_context3(codec));
    if (!dec) {
        return make_error(ErrorCode::InternalError, "avcodec_alloc_context3 failed");
    }
    rc = avcodec_parameters_to_context(dec.get(), par);
    if (rc < 0) {
        return ffmpeg_error(ErrorCode::InternalError, "avcodec_parameters_to_context", rc);
    }
    dec->pkt_timebase = time_base;
    if (info.media_kind == MediaKind::Video) {
        // Stills and GIFs gain nothing from threads. Every thread holds on to frames, so
        // FFmpeg's own pick (up to 16) breaks the RAM target of SPEC section 9.
        dec->thread_count = std::min(av_cpu_count(), 4);
    }
    rc = avcodec_open2(dec.get(), codec, nullptr);
    if (rc < 0) {
        return ffmpeg_error(ErrorCode::UnsupportedFormat, "avcodec_open2", rc);
    }

    frame.reset(av_frame_alloc());
    pkt.reset(av_packet_alloc());
    if (!frame || !pkt) {
        return make_error(ErrorCode::InternalError, "cannot allocate the frame or packet");
    }
    return Status::success();
}

Result<ReadStatus> MediaReader::Impl::read_frame(std::uint32_t width, std::uint32_t height,
                                                 VideoFrame& out, Rgb background) {
    if (width == 0 || height == 0 || width > kMaxSourceDim || height > kMaxSourceDim) {
        return make_error(ErrorCode::InvalidArgument,
                          "target size must be 1.." + std::to_string(kMaxSourceDim) + " per axis");
    }
    std::uint64_t pixels = 0;
    std::uint64_t bytes = 0;
    if (!checked_mul(width, height, pixels) || pixels > kMaxSourcePixels ||
        !checked_mul(pixels, 3, bytes)) {
        return make_error(ErrorCode::LimitExceeded, "target size is over the pixel cap");
    }

    for (;;) {
        int rc = avcodec_receive_frame(dec.get(), frame.get());
        if (rc == 0) {
            const Result<Emitted> emitted = emit_frame(width, height, bytes, out, background);
            if (const Error* error = emitted.error_if()) {
                return *error;
            }
            if (*emitted.value_if() == Emitted::Frame) {
                return ReadStatus::Frame;
            }
            if (*emitted.value_if() == Emitted::Mislanded) {
                if (Status retried = retry_seek(); !retried.ok()) {
                    return retried.error();
                }
            }
            continue;
        }
        if (rc == AVERROR_EOF || (rc == AVERROR(EAGAIN) && draining)) {
            if (!seek_unverified) {
                return ReadStatus::EndOfStream;
            }
            // The seek landed where nothing more can be decoded.
            if (Status retried = retry_seek(); !retried.ok()) {
                return retried.error();
            }
            continue;
        }
        if (rc != AVERROR(EAGAIN)) {
            return ffmpeg_error(ErrorCode::DecodeError, "avcodec_receive_frame", rc);
        }

        // The decoder wants more input.
        rc = av_read_frame(fmt.get(), pkt.get());
        if (rc == AVERROR_EOF) {
            rc = avcodec_send_packet(dec.get(), nullptr);  // start draining
            if (rc < 0) {
                return ffmpeg_error(ErrorCode::DecodeError, "avcodec_send_packet (flush)", rc);
            }
            draining = true;
            continue;
        }
        if (rc < 0) {
            return ffmpeg_error(ErrorCode::IoError, "av_read_frame", rc);
        }
        if (pkt->stream_index != video_index) {
            av_packet_unref(pkt.get());  // audio and other streams are skipped
            continue;
        }
        rc = avcodec_send_packet(dec.get(), pkt.get());
        av_packet_unref(pkt.get());
        if (rc < 0) {
            // EAGAIN is a bug here too: receive_frame just said it wants input.
            return ffmpeg_error(ErrorCode::DecodeError, "avcodec_send_packet", rc);
        }
    }
}

Status MediaReader::Impl::flatten_alpha(Rgb background) {
    const int w = frame->width;
    const int h = frame->height;
    std::uint64_t pixels = 0;
    std::uint64_t bytes = 0;
    if (!checked_mul(static_cast<std::uint64_t>(w), static_cast<std::uint64_t>(h), pixels) ||
        !checked_mul(pixels, 4, bytes)) {
        return make_error(ErrorCode::LimitExceeded, "source is over the pixel cap");
    }
    if (rgba.size() != bytes) {
        rgba.resize(static_cast<std::size_t>(bytes));
    }

    // Same size in and out: this only converts the pixel format (no scaling).
    sws.reset(sws_getCachedContext(sws.release(), w, h, static_cast<AVPixelFormat>(frame->format),
                                   w, h, AV_PIX_FMT_RGBA, SWS_BILINEAR | kSwsExact, nullptr, nullptr,
                                   nullptr));
    if (!sws) {
        return make_error(ErrorCode::UnsupportedFormat, "cannot convert this pixel format to RGBA");
    }
    const std::array<std::uint8_t*, 4> dst{rgba.data(), nullptr, nullptr, nullptr};
    const std::array<int, 4> dst_stride{w * 4, 0, 0, 0};
    const int rows = sws_scale(sws.get(), frame->data, frame->linesize, 0, h, dst.data(),
                               dst_stride.data());
    if (rows != h) {
        return make_error(ErrorCode::DecodeError, "sws_scale produced " + std::to_string(rows) +
                                                      " rows, expected " + std::to_string(h));
    }
    blend_over(rgba.data(), static_cast<std::size_t>(pixels), background);
    return Status::success();
}

Result<Emitted> MediaReader::Impl::emit_frame(std::uint32_t width, std::uint32_t height,
                                              std::uint64_t bytes, VideoFrame& out,
                                              Rgb background) {
    const ffmpeg::FrameUnref release(frame.get());
    if (Status size = check_source_size(frame->width, frame->height); !size.ok()) {
        return size.error();  // the stream changed size mid-way
    }

    std::int64_t pts_us = 0;  // a still image has no timeline
    std::int64_t duration_us = 0;
    if (info.media_kind != MediaKind::Image) {
        pts_us = next_pts_us;
        // A GIF's frames are back to back, so its timeline is the sum of the clamped
        // delays; the demuxer's timestamps would still advance by 10 ms per frame.
        // (Its seek always restarts at the first frame, where next_pts_us is 0.)
        if (!is_gif && frame->best_effort_timestamp != AV_NOPTS_VALUE) {
            std::int64_t since_start = 0;
            if (!checked_sub(frame->best_effort_timestamp, start_ts, since_start)) {
                return frame_time_out_of_range();
            }
            pts_us = to_us(since_start);  // INT64_MIN, so out of range, if it does not fit
        }
        duration_us = frame->duration > 0 ? to_us(frame->duration) : fallback_duration_us;
        if (is_gif && duration_us <= kGifMaxQuirkDelayUs) {
            duration_us = kGifDefaultDelayUs;
        }
        if (!is_frame_time(pts_us) || !is_frame_time(duration_us)) {
            return frame_time_out_of_range();
        }
    }
    // A demuxer seek is used only if it leads to a keyframe at or before the
    // target. MPEG-TS seeks to a byte position, which can be past the target or
    // between keyframes, where the decoder shows damaged pictures. Such pictures
    // (and the B-frames before the first keyframe) are dropped unscaled, up to
    // the target; past it, the seek has failed.
    if (seek_unverified) {
        if (pts_us > skip_before_us) {
            return Emitted::Mislanded;
        }
        if ((frame->flags & AV_FRAME_FLAG_KEY) == 0) {
            return Emitted::Skipped;
        }
        seek_unverified = false;
    }
    next_pts_us = pts_us + duration_us;

    // A frame without a duration covers just its own timestamp.
    const std::int64_t end_us = pts_us + (duration_us > 0 ? duration_us : 1);
    if (skip_before_us != kNoSkip) {
        if (end_us <= skip_before_us) {
            return Emitted::Skipped;
        }
        skip_before_us = kNoSkip;
    }

    // An alpha source is flattened over the background at its own size first:
    // SWS_AREA averages straight RGBA, so scaling before the blend would mix the
    // hidden color of transparent pixels into the edges. The flattened buffer is
    // then scaled as RGB0 (the fourth byte is ignored).
    const auto src_fmt = static_cast<AVPixelFormat>(frame->format);
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(src_fmt);
    const bool has_alpha = desc != nullptr && (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0;

    ffmpeg::SwsPtr* scale_ctx = &sws;
    AVPixelFormat scale_fmt = src_fmt;
    std::array<const std::uint8_t*, 4> src_data{frame->data[0], frame->data[1], frame->data[2],
                                                frame->data[3]};
    std::array<int, 4> src_stride{frame->linesize[0], frame->linesize[1], frame->linesize[2],
                                  frame->linesize[3]};
    if (has_alpha) {
        if (Status flat = flatten_alpha(background); !flat.ok()) {
            return flat.error();
        }
        scale_ctx = &sws_alpha;
        scale_fmt = AV_PIX_FMT_RGB0;
        src_data = {rgba.data(), nullptr, nullptr, nullptr};
        src_stride = {frame->width * 4, 0, 0, 0};
    }

    // Reuses the context while the source and target sizes stay the same.
    scale_ctx->reset(sws_getCachedContext(
        scale_ctx->release(), frame->width, frame->height, scale_fmt, static_cast<int>(width),
        static_cast<int>(height), AV_PIX_FMT_RGB24, SWS_AREA | kSwsExact, nullptr, nullptr,
        nullptr));
    if (!*scale_ctx) {
        return make_error(ErrorCode::UnsupportedFormat, "cannot scale this pixel format to RGB24");
    }

    if (out.width != width || out.height != height) {
        out.rgb24.resize(static_cast<std::size_t>(bytes));
        out.width = width;
        out.height = height;
    }
    const std::array<std::uint8_t*, 4> dst{out.rgb24.data(), nullptr, nullptr, nullptr};
    const std::array<int, 4> dst_stride{static_cast<int>(width * 3), 0, 0, 0};
    const int rows = sws_scale(scale_ctx->get(), src_data.data(), src_stride.data(), 0,
                               frame->height, dst.data(), dst_stride.data());
    if (rows != static_cast<int>(height)) {
        return make_error(ErrorCode::DecodeError, "sws_scale produced " + std::to_string(rows) +
                                                      " rows, expected " + std::to_string(height));
    }
    out.pts_us = pts_us;
    out.duration_us = duration_us;
    return Emitted::Frame;
}

Result<bool> MediaReader::Impl::seek_demuxer(std::int64_t position_us) {
    // Round down: rounding up could land on a keyframe just after the target.
    const std::int64_t ts = av_rescale_q_rnd(position_us, kMicros, time_base, AV_ROUND_DOWN);
    std::int64_t stream_ts = 0;
    if (ts == std::numeric_limits<std::int64_t>::min() || !checked_add(ts, start_ts, stream_ts)) {
        return make_error(ErrorCode::InvalidArgument, "seek target is out of range");
    }
    // A failed seek leaves the demuxer where it was.
    if (av_seek_frame(fmt.get(), video_index, stream_ts, AVSEEK_FLAG_BACKWARD) < 0) {
        return false;
    }
    avcodec_flush_buffers(dec.get());  // also clears the end-of-stream drain state
    draining = false;
    seek_position_us = position_us;
    next_pts_us = 0;
    return true;
}

Status MediaReader::Impl::seek_us(std::int64_t target_us) {
    if (target_us < 0) {
        return make_error(ErrorCode::InvalidArgument, "seek target must not be negative");
    }

    bool repositioned = false;
    if (info.media_kind != MediaKind::Image) {
        const Result<bool> moved = seek_demuxer(target_us);
        if (const Error* error = moved.error_if()) {
            return *error;
        }
        repositioned = *moved.value_if();
    }
    if (!repositioned) {
        return reopen_for(target_us);  // the reopen recovers from a failed seek
    }
    seek_unverified = true;
    skip_before_us = target_us;
    seek_retry = 0;
    return Status::success();
}

Status MediaReader::Impl::retry_seek() {
    const std::int64_t target_us = skip_before_us;
    while (seek_retry < kSeekBackoffUs.size()) {
        const std::int64_t step_us = kSeekBackoffUs[seek_retry++];
        const std::int64_t position_us = target_us > step_us ? target_us - step_us : 0;
        if (position_us == seek_position_us) {
            continue;  // clamped to the start again: nothing new to try
        }
        // A position past the demuxer's range or a failed seek only means: next step.
        const Result<bool> moved = seek_demuxer(position_us);
        if (const bool* repositioned = moved.value_if(); repositioned != nullptr && *repositioned) {
            return Status::success();  // still unverified: the next frame decides
        }
    }
    return reopen_for(target_us);
}

Status MediaReader::Impl::reopen_for(std::int64_t target_us) {
    Impl fresh;
    if (Status reopened = fresh.open(path); !reopened.ok()) {
        return reopened;
    }
    fresh.skip_before_us = target_us;
    *this = std::move(fresh);
    return Status::success();
}

void set_media_log_quiet() noexcept { av_log_set_level(AV_LOG_QUIET); }

MediaReader::MediaReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
MediaReader::MediaReader(MediaReader&&) noexcept = default;
MediaReader& MediaReader::operator=(MediaReader&&) noexcept = default;
MediaReader::~MediaReader() = default;

Result<MediaReader> MediaReader::open(const std::filesystem::path& path) {
    auto impl = std::make_unique<Impl>();
    if (Status opened = impl->open(path); !opened.ok()) {
        return opened.error();
    }
    return MediaReader(std::move(impl));
}

const MediaInfo& MediaReader::info() const noexcept { return impl_->info; }

Result<ReadStatus> MediaReader::read_frame(std::uint32_t width, std::uint32_t height,
                                           VideoFrame& out, Rgb background) {
    return impl_->read_frame(width, height, out, background);
}

Status MediaReader::seek_us(std::int64_t target_us) { return impl_->seek_us(target_us); }

}  // namespace vglyph
