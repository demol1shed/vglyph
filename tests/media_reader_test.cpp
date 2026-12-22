#include <array>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <vector>

#include "checked_math.hpp"
#include "media_fixture.hpp"
#include "test_framework.hpp"
#include "vglyph/convert.hpp"
#include "vglyph/media_reader.hpp"

using vglyph::ErrorCode;
using vglyph::MediaKind;
using vglyph::MediaReader;
using vglyph::ReadStatus;
using vglyph::Rgb;
using vglyph::VideoFrame;
using namespace vglyph_test;

namespace {

constexpr Rgb kRed{255, 0, 0};
constexpr Rgb kGreen{0, 255, 0};
constexpr Rgb kBlue{0, 0, 255};
constexpr Rgb kWhite{255, 255, 255};
// Deliberately not black, so an ignored or black-composited alpha cannot pass by accident.
constexpr Rgb kBackground{10, 20, 30};

// A fixture that cannot be written is a failure; say why, since the cause is
// usually an FFmpeg build without the needed encoder.
bool fixture_ok(const vglyph::Status& status) {
    if (!status.ok()) {
        vglyph_test::out("  fixture failed: %s\n", status.error().detail.c_str());
    }
    return status.ok();
}

// Opens `path`, recording a failure (and leaving `reader` empty) if it cannot.
void open_ok(const fs::path& path, std::optional<MediaReader>& reader) {
    vglyph::Result<MediaReader> r = MediaReader::open(path);
    VGLYPH_CHECK(r.ok());
    if (MediaReader* opened = r.value_if()) {
        reader.emplace(std::move(*opened));
    } else if (const vglyph::Error* e = r.error_if()) {
        vglyph_test::out("  open failed: %s\n", e->detail.c_str());
    }
}

// Reads one frame; a decode error is recorded as a failure and reported as EndOfStream.
ReadStatus next(MediaReader& reader, std::uint32_t w, std::uint32_t h, VideoFrame& frame) {
    const vglyph::Result<ReadStatus> r = reader.read_frame(w, h, frame, kBackground);
    const ReadStatus* status = r.value_if();
    VGLYPH_CHECK(status != nullptr);
    if (status == nullptr) {
        if (const vglyph::Error* e = r.error_if()) {
            vglyph_test::out("  read_frame failed: %s\n", e->detail.c_str());
        }
        return ReadStatus::EndOfStream;
    }
    return *status;
}

Rgb pixel(const VideoFrame& f, std::uint32_t x, std::uint32_t y) {
    const std::size_t i = (static_cast<std::size_t>(y) * f.width + x) * 3;
    return Rgb{f.rgb24[i], f.rgb24[i + 1], f.rgb24[i + 2]};
}

bool near(Rgb p, Rgb want, int tolerance) {
    return std::abs(p.r - want.r) <= tolerance && std::abs(p.g - want.g) <= tolerance &&
           std::abs(p.b - want.b) <= tolerance;
}

// One channel of a straight-alpha blend over a background channel (rounded).
std::uint8_t blend(int channel, int alpha, int background) {
    return static_cast<std::uint8_t>((channel * alpha + background * (255 - alpha) + 127) / 255);
}

bool has_code(const vglyph::Result<MediaReader>& r, ErrorCode code) {
    const vglyph::Error* e = r.error_if();
    return e != nullptr && e->code == code;
}

std::vector<FixtureFrame> mp4_frames(const std::vector<std::int64_t>& pts_ms,
                                     const std::vector<std::int64_t>& duration_ms,
                                     const std::vector<Rgb>& colors, int w, int h) {
    std::vector<FixtureFrame> frames(pts_ms.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        frames[i].rgb24 = solid_rgb(w, h, colors[i % colors.size()]);
        frames[i].pts = pts_ms[i];
        frames[i].duration = duration_ms[i];
    }
    return frames;
}

}  // namespace

// ---- Error paths --------------------------------------------------------------

VGLYPH_TEST(open_missing_file_is_io_error) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(has_code(MediaReader::open(dir.file("missing.png")), ErrorCode::IoError));
}

#ifndef _WIN32  // NTFS file names cannot contain ':'
// Only relative names can look like "<protocol>:<rest>".
VGLYPH_TEST(open_treats_a_name_with_a_colon_as_a_local_file) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    for (const char* name : {"a:b.png", "concat:c.png"}) {
        VGLYPH_CHECK(fixture_ok(write_png(dir.file(name), 8, 8, solid_rgb(8, 8, kRed))));
    }
    const vglyph_test::ScopedCwd cwd(dir.file("."));
    VGLYPH_CHECK(cwd.ok());
    VGLYPH_CHECK(MediaReader::open("a:b.png").ok());
    // There is no "c.png": the concat protocol would fail to find it.
    VGLYPH_CHECK(MediaReader::open("concat:c.png").ok());
}
#endif

VGLYPH_TEST(open_treats_a_name_with_a_percent_sequence_as_one_file) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("a%d.png"), 8, 8, solid_rgb(8, 8, kRed))));
    const auto opened = MediaReader::open(dir.file("a%d.png"));
    VGLYPH_CHECK(opened.ok());
    if (const MediaReader* reader = opened.value_if()) {
        VGLYPH_CHECK(reader->info().media_kind == vglyph::MediaKind::Image);
    }
}

VGLYPH_TEST(open_garbage_is_unsupported_format) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::vector<std::uint8_t> junk(256, 'x');
    VGLYPH_CHECK(write_file(dir.file("junk.bin"), junk));
    VGLYPH_CHECK(has_code(MediaReader::open(dir.file("junk.bin")), ErrorCode::UnsupportedFormat));
}

VGLYPH_TEST(open_truncated_mp4_fails_cleanly) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const auto frames = mp4_frames({0, 100, 200}, {100, 100, 100}, {kRed, kGreen}, 32, 32);
    VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("full.mp4"), 32, 32, frames)));
    std::vector<std::uint8_t> bytes;
    VGLYPH_CHECK(read_file(dir.file("full.mp4"), bytes));
    bytes.resize(bytes.size() / 2);  // the moov atom sits at the end of the file
    VGLYPH_CHECK(write_file(dir.file("cut.mp4"), bytes));
    VGLYPH_CHECK(!MediaReader::open(dir.file("cut.mp4")).ok());
}

VGLYPH_TEST(open_rejects_source_over_the_dimension_cap) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const int too_wide = static_cast<int>(vglyph::kMaxSourceDim) + 1;
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("wide.png"), too_wide, 1,
                           solid_rgb(too_wide, 1, kWhite))));
    VGLYPH_CHECK(has_code(MediaReader::open(dir.file("wide.png")), ErrorCode::LimitExceeded));
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("tall.png"), 1, too_wide,
                           solid_rgb(1, too_wide, kWhite))));
    VGLYPH_CHECK(has_code(MediaReader::open(dir.file("tall.png")), ErrorCode::LimitExceeded));
}

VGLYPH_TEST(read_frame_rejects_bad_target_sizes_without_consuming_a_frame) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("a.png"), 4, 4, solid_rgb(4, 4, kRed))));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.png"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    const std::array<std::array<std::uint32_t, 2>, 3> bad{
        {{0, 2}, {2, 0}, {vglyph::kMaxSourceDim + 1, 2}}};
    for (const auto& size : bad) {
        const vglyph::Result<ReadStatus> r = reader->read_frame(size[0], size[1], frame, kBackground);
        const vglyph::Error* e = r.error_if();
        VGLYPH_CHECK(e != nullptr && e->code == ErrorCode::InvalidArgument);
    }
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::Frame);  // still there
}

// ---- Still image --------------------------------------------------------------

VGLYPH_TEST(png_reads_scaled_quadrants_then_ends) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("q.png"), 4, 4,
                           quadrants_rgb(4, 4, {kRed, kGreen, kBlue, kWhite}))));
    std::optional<MediaReader> reader;
    open_ok(dir.file("q.png"), reader);
    if (!reader) {
        return;
    }
    const vglyph::MediaInfo& info = reader->info();
    VGLYPH_CHECK(info.media_kind == MediaKind::Image);
    VGLYPH_CHECK(info.src_width == 4 && info.src_height == 4);
    VGLYPH_CHECK(info.codec_name == "png");
    VGLYPH_CHECK(!info.pixel_format_name.empty());
    VGLYPH_CHECK(info.avg_fps == 0.0 && info.duration_us == 0);
    VGLYPH_CHECK(!info.has_audio && info.audio_stream_index == -1);

    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.width == 2 && frame.height == 2 && frame.rgb24.size() == 12);
    VGLYPH_CHECK(frame.pts_us == 0 && frame.duration_us == 0);
    VGLYPH_CHECK(near(pixel(frame, 0, 0), kRed, 2));
    VGLYPH_CHECK(near(pixel(frame, 1, 0), kGreen, 2));
    VGLYPH_CHECK(near(pixel(frame, 0, 1), kBlue, 2));
    VGLYPH_CHECK(near(pixel(frame, 1, 1), kWhite, 2));

    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::EndOfStream);
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::EndOfStream);  // and stays there
}

// A lossless 4x4 WebP with red, green, blue and white 2x2 quadrants, made with
// `ffmpeg -i <quadrants> -c:v libwebp -lossless 1`. Embedded because the vcpkg
// FFmpeg on Windows has no WebP encoder; only its native decoder is under test.
constexpr std::array<std::uint8_t, 52> kQuadrantsWebp{
    0x52, 0x49, 0x46, 0x46, 0x2c, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56,
    0x50, 0x38, 0x4c, 0x1f, 0x00, 0x00, 0x00, 0x2f, 0x03, 0xc0, 0x00, 0x00, 0x1f,
    0x20, 0x10, 0x48, 0xde, 0x1f, 0x3a, 0x8d, 0xf9, 0x17, 0x10, 0x14, 0xfc, 0x1f,
    0xdd, 0xfc, 0x47, 0x64, 0x0f, 0xe0, 0x5a, 0xf0, 0x11, 0xfd, 0x0f, 0x06, 0x00};

// The same quadrants at 8x8 with `-lossless 0 -quality 100` (VP8, 4:2:0).
constexpr std::array<std::uint8_t, 136> kQuadrantsLossyWebp{
    0x52, 0x49, 0x46, 0x46, 0x80, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50, 0x56,
    0x50, 0x38, 0x20, 0x74, 0x00, 0x00, 0x00, 0xb0, 0x03, 0x00, 0x9d, 0x01, 0x2a,
    0x08, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x25, 0xb0, 0x02, 0x74, 0xba, 0x01,
    0xf8, 0x01, 0xfa, 0x81, 0xfd, 0x01, 0x9f, 0xff, 0xb8, 0x01, 0xbc, 0x01, 0xfc,
    0x80, 0x15, 0xb3, 0x28, 0xef, 0x00, 0x00, 0xfe, 0xff, 0xfe, 0xc1, 0x1b, 0xff,
    0xe7, 0x17, 0x7f, 0xff, 0xa3, 0x8a, 0xff, 0xff, 0x64, 0x6a, 0x03, 0xff, 0xff,
    0xb6, 0xdf, 0xfe, 0x60, 0xc5, 0x8e, 0xf8, 0xd4, 0x59, 0xff, 0x07, 0x9b, 0xa2,
    0x54, 0x48, 0xff, 0xed, 0xd7, 0xfb, 0x77, 0x3d, 0x43, 0xff, 0x96, 0x18, 0xeb,
    0xbc, 0xff, 0xff, 0xf0, 0x40, 0xed, 0xbd, 0x15, 0x9f, 0x37, 0x8e, 0x77, 0xff,
    0x9a, 0xcf, 0xc8, 0x05, 0xe5, 0xec, 0xdf, 0xfe, 0x0c, 0xae, 0x02, 0x23, 0x3f,
    0xff, 0xc7, 0xa6, 0x70, 0x00, 0x00};

namespace {

// Reads a `size` x `size` quadrant picture at half size. Lossy WebP drifts a few
// levels from the source colors, hence `tolerance`. Keep the output 4 px or wider
// for 4:2:0 input: swscale returns wrong colors at 2 px.
void expect_webp_quadrants(const std::vector<std::uint8_t>& bytes, std::uint32_t size,
                           int tolerance) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(write_file(dir.file("q.webp"), bytes));
    std::optional<MediaReader> reader;
    open_ok(dir.file("q.webp"), reader);
    if (!reader) {
        return;
    }
    const vglyph::MediaInfo& info = reader->info();
    VGLYPH_CHECK(info.media_kind == MediaKind::Image);
    VGLYPH_CHECK(info.src_width == size && info.src_height == size);
    VGLYPH_CHECK(info.codec_name == "webp");

    const std::uint32_t half = size / 2;
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, half, half, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.width == half && frame.height == half);
    VGLYPH_CHECK(near(pixel(frame, 0, 0), kRed, tolerance));
    VGLYPH_CHECK(near(pixel(frame, half - 1, 0), kGreen, tolerance));
    VGLYPH_CHECK(near(pixel(frame, 0, half - 1), kBlue, tolerance));
    VGLYPH_CHECK(near(pixel(frame, half - 1, half - 1), kWhite, tolerance));
    VGLYPH_CHECK(next(*reader, half, half, frame) == ReadStatus::EndOfStream);
}

}  // namespace

VGLYPH_TEST(lossless_webp_reads_scaled_quadrants_then_ends) {
    expect_webp_quadrants({kQuadrantsWebp.begin(), kQuadrantsWebp.end()}, 4, 2);
}

VGLYPH_TEST(lossy_webp_reads_scaled_quadrants_then_ends) {
    expect_webp_quadrants({kQuadrantsLossyWebp.begin(), kQuadrantsLossyWebp.end()}, 8, 8);
}

// ---- Alpha --------------------------------------------------------------------

VGLYPH_TEST(png_alpha_is_composited_over_the_background) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    // Opaque red, fully transparent white, half-transparent (200,100,50), opaque blue.
    const std::vector<std::uint8_t> rgba{255, 0,   0,  255,  255, 255, 255, 0,
                                         200, 100, 50, 128,  0,   0,   255, 255};
    VGLYPH_CHECK(fixture_ok(write_png_rgba(dir.file("a.png"), 4, 1, rgba)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.png"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 4, 1, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(near(pixel(frame, 0, 0), kRed, 1));
    VGLYPH_CHECK(near(pixel(frame, 1, 0), kBackground, 1));  // not the hidden white
    const Rgb half{blend(200, 128, kBackground.r), blend(100, 128, kBackground.g),
                   blend(50, 128, kBackground.b)};
    VGLYPH_CHECK(near(pixel(frame, 2, 0), half, 1));
    VGLYPH_CHECK(near(pixel(frame, 3, 0), kBlue, 1));
}

// SWS_AREA averages straight RGBA, so scaling before the blend would haze the
// edge with the hidden white of the transparent half.
VGLYPH_TEST(png_alpha_is_composited_before_scaling) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    // Left half opaque red, right half transparent white; the 1x1 result averages both.
    constexpr int kWidth = 8;
    std::vector<std::uint8_t> rgba;
    for (int x = 0; x < kWidth; ++x) {
        const bool left = x < kWidth / 2;
        rgba.insert(rgba.end(), {static_cast<std::uint8_t>(255), static_cast<std::uint8_t>(left ? 0 : 255),
                                 static_cast<std::uint8_t>(left ? 0 : 255), static_cast<std::uint8_t>(left ? 255 : 0)});
    }
    VGLYPH_CHECK(fixture_ok(write_png_rgba(dir.file("a.png"), kWidth, 1, rgba)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.png"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 1, 1, frame) == ReadStatus::Frame);
    const Rgb average{static_cast<std::uint8_t>((kRed.r + kBackground.r) / 2),
                      static_cast<std::uint8_t>((kRed.g + kBackground.g) / 2),
                      static_cast<std::uint8_t>((kRed.b + kBackground.b) / 2)};
    VGLYPH_CHECK(near(pixel(frame, 0, 0), average, 2));
}

VGLYPH_TEST(gif_transparent_pixels_show_the_background) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    // Frame 1 is all transparent (palette entry 3); frame 2 is opaque red. Only the
    // first frame is checked for the background, because with disposal 1 a later
    // transparent frame would show the previous one.
    const std::vector<GifFrame> gif_frames{{3, 10, 3}, {0, 10, -1}};
    VGLYPH_CHECK(write_file(dir.file("a.gif"),
                            make_gif(4, 4, {kRed, kGreen, kBlue, kWhite}, gif_frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.gif"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(near(pixel(frame, 1, 1), kBackground, 2));
    VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(near(pixel(frame, 1, 1), kRed, 2));
}

// ---- Animated GIF -------------------------------------------------------------

VGLYPH_TEST(gif_reads_frames_with_delays_and_the_zero_delay_clamp) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::vector<GifFrame> gif_frames{{0, 20}, {1, 0}, {2, 5}};  // red 200 ms, green 0 cs, blue 50 ms
    VGLYPH_CHECK(write_file(dir.file("a.gif"),
                            make_gif(4, 4, {kRed, kGreen, kBlue, kWhite}, gif_frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.gif"), reader);
    if (!reader) {
        return;
    }
    VGLYPH_CHECK(reader->info().media_kind == MediaKind::AnimatedImage);
    VGLYPH_CHECK(reader->info().src_width == 4 && reader->info().src_height == 4);

    const std::array<Rgb, 3> colors{kRed, kGreen, kBlue};
    const std::array<std::int64_t, 3> pts_us{0, 200'000, 300'000};
    const std::array<std::int64_t, 3> duration_us{200'000, 100'000, 50'000};  // 0 cs becomes 100 ms
    VideoFrame frame;
    for (std::size_t i = 0; i < 3; ++i) {
        VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::Frame);
        VGLYPH_CHECK(near(pixel(frame, 1, 1), colors[i], 2));
        VGLYPH_CHECK(frame.pts_us == pts_us[i]);
        VGLYPH_CHECK(frame.duration_us == duration_us[i]);
    }
    VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::EndOfStream);
}

// ---- Video --------------------------------------------------------------------

VGLYPH_TEST(mp4_constant_frame_rate) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const auto frames = mp4_frames({0, 100, 200, 300, 400}, {100, 100, 100, 100, 100},
                                   {kRed, kGreen, kBlue, kWhite, kRed}, 32, 32);
    VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("cfr.mp4"), 32, 32, frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("cfr.mp4"), reader);
    if (!reader) {
        return;
    }
    const vglyph::MediaInfo& info = reader->info();
    VGLYPH_CHECK(info.media_kind == MediaKind::Video);
    VGLYPH_CHECK(info.src_width == 32 && info.src_height == 32);
    VGLYPH_CHECK(info.avg_fps > 9.5 && info.avg_fps < 10.5);
    VGLYPH_CHECK(info.duration_us > 0);

    const std::array<Rgb, 5> colors{kRed, kGreen, kBlue, kWhite, kRed};
    VideoFrame frame;
    for (std::int64_t i = 0; i < 5; ++i) {
        VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);
        VGLYPH_CHECK(frame.pts_us == i * 100'000);
        VGLYPH_CHECK(frame.duration_us == 100'000);
        VGLYPH_CHECK(near(pixel(frame, 4, 4), colors[static_cast<std::size_t>(i)], 40));
    }
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);
}

#ifdef __linux__
// Every decoder thread holds on to frames, so their number is what bounds memory.
VGLYPH_TEST(video_is_decoded_on_at_most_four_threads) {
    const auto count_threads = [] {
        std::error_code ec;
        int n = 0;
        for (fs::directory_iterator it("/proc/self/task", ec); !ec && it != fs::directory_iterator();
             it.increment(ec)) {
            ++n;
        }
        VGLYPH_CHECK(!ec);
        return n;
    };
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const fs::path path = dir.file("a.mp4");
    VGLYPH_CHECK(fixture_ok(write_mp4(path, 32, 32, mp4_frames({0, 40}, {40, 40}, {kRed}, 32, 32))));

    const int before = count_threads();
    std::optional<MediaReader> reader;
    open_ok(path, reader);
    const int added = count_threads() - before;
    VGLYPH_CHECK(added <= 4);
    VGLYPH_CHECK(av_cpu_count() == 1 || added >= 1);
}
#endif

VGLYPH_TEST(mp4_variable_frame_rate_keeps_per_frame_timing) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const auto frames = mp4_frames({0, 100, 150, 400}, {100, 50, 250, 100},
                                   {kRed, kGreen, kBlue, kWhite}, 32, 32);
    VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("vfr.mp4"), 32, 32, frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("vfr.mp4"), reader);
    if (!reader) {
        return;
    }
    const std::array<std::int64_t, 4> pts_us{0, 100'000, 150'000, 400'000};
    const std::array<std::int64_t, 4> duration_us{100'000, 50'000, 250'000, 100'000};
    VideoFrame frame;
    for (std::size_t i = 0; i < 4; ++i) {
        VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);
        VGLYPH_CHECK(frame.pts_us == pts_us[i]);
        VGLYPH_CHECK(frame.duration_us == duration_us[i]);
    }
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);
}

// Reading yuv420p at its own size takes swscale's unscaled path. Without accurate
// rounding it skips the last columns for some widths and writes past the buffer.
VGLYPH_TEST(same_size_yuv420p_reads_fill_the_frame_and_nothing_more) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    constexpr int kHeight = 18;
    constexpr std::size_t kGuardBytes = 128;
    constexpr std::uint8_t kGuard = 7;
    for (const int width : {10, 17, 18, 32, 34, 40, 50}) {
        const auto frames = mp4_frames({0}, {100}, {kWhite}, width, kHeight);
        VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("w.mp4"), width, kHeight, frames)));
        std::optional<MediaReader> reader;
        open_ok(dir.file("w.mp4"), reader);
        if (!reader) {
            return;
        }
        // A frame already at the target size is not resized, so the extra bytes
        // stay behind the pixels and show any write past their end.
        VideoFrame frame;
        frame.width = static_cast<std::uint32_t>(width);
        frame.height = kHeight;
        const std::size_t bytes = static_cast<std::size_t>(width) * kHeight * 3;
        frame.rgb24.assign(bytes + kGuardBytes, kGuard);
        VGLYPH_CHECK(next(*reader, frame.width, frame.height, frame) == ReadStatus::Frame);

        bool filled = true;
        for (std::uint32_t y = 0; y < frame.height; ++y) {
            for (std::uint32_t x = 0; x < frame.width; ++x) {
                filled = filled && near(pixel(frame, x, y), kWhite, 12);
            }
        }
        bool guard_intact = true;
        for (std::size_t i = bytes; i < frame.rgb24.size(); ++i) {
            guard_intact = guard_intact && frame.rgb24[i] == kGuard;
        }
        if (!filled || !guard_intact) {
            vglyph_test::out("  width %d: filled=%d guard_intact=%d\n", width, filled, guard_intact);
        }
        VGLYPH_CHECK(filled);
        VGLYPH_CHECK(guard_intact);
    }
}

VGLYPH_TEST(target_size_may_change_between_reads) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const auto frames = mp4_frames({0, 100, 200}, {100, 100, 100}, {kRed, kGreen, kBlue}, 32, 32);
    VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("s.mp4"), 32, 32, frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("s.mp4"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.width == 8 && frame.height == 8 && frame.rgb24.size() == 8 * 8 * 3);
    VGLYPH_CHECK(near(pixel(frame, 4, 4), kRed, 40));
    VGLYPH_CHECK(next(*reader, 4, 2, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.width == 4 && frame.height == 2 && frame.rgb24.size() == 4 * 2 * 3);
    VGLYPH_CHECK(near(pixel(frame, 2, 1), kGreen, 40));
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.width == 8 && frame.height == 8 && frame.rgb24.size() == 8 * 8 * 3);
    VGLYPH_CHECK(near(pixel(frame, 4, 4), kBlue, 40));
}

// ---- Seeking ------------------------------------------------------------------

namespace {

// Five 100 ms frames: red, green, blue, white, red.
bool write_cfr_mp4(const fs::path& path) {
    const auto frames = mp4_frames({0, 100, 200, 300, 400}, {100, 100, 100, 100, 100},
                                   {kRed, kGreen, kBlue, kWhite, kRed}, 32, 32);
    return fixture_ok(write_mp4(path, 32, 32, frames));
}

// Reads one frame after a seek and checks which frame it is.
void expect_frame_at(MediaReader& reader, std::int64_t seek_us, std::int64_t pts_us,
                     std::int64_t duration_us, Rgb color, int tolerance) {
    VGLYPH_CHECK(reader.seek_us(seek_us).ok());
    VideoFrame frame;
    const ReadStatus status = next(reader, 8, 8, frame);
    VGLYPH_CHECK(status == ReadStatus::Frame);
    if (status != ReadStatus::Frame) {
        return;  // there are no pixels to check
    }
    if (frame.pts_us != pts_us || frame.duration_us != duration_us) {
        vglyph_test::out("  seek %lld: got pts %lld dur %lld, want pts %lld dur %lld\n",
                         static_cast<long long>(seek_us), static_cast<long long>(frame.pts_us),
                         static_cast<long long>(frame.duration_us), static_cast<long long>(pts_us),
                         static_cast<long long>(duration_us));
    }
    VGLYPH_CHECK(frame.pts_us == pts_us);
    VGLYPH_CHECK(frame.duration_us == duration_us);
    VGLYPH_CHECK(near(pixel(frame, 4, 4), color, tolerance));
}

}  // namespace

VGLYPH_TEST(mp4_seek_returns_the_frame_covering_the_target) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(write_cfr_mp4(dir.file("cfr.mp4")));
    std::optional<MediaReader> reader;
    open_ok(dir.file("cfr.mp4"), reader);
    if (!reader) {
        return;
    }
    expect_frame_at(*reader, 250'000, 200'000, 100'000, kBlue, 40);   // inside a frame
    expect_frame_at(*reader, 300'000, 300'000, 100'000, kWhite, 40);  // exactly on a frame start
    expect_frame_at(*reader, 399'999, 300'000, 100'000, kWhite, 40);  // last microsecond of a frame
    expect_frame_at(*reader, 0, 0, 100'000, kRed, 40);                // back to the start

    // Reading on after a seek continues in order.
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(frame.pts_us == 100'000);
}

VGLYPH_TEST(mp4_seek_past_the_end_then_back_works) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(write_cfr_mp4(dir.file("cfr.mp4")));
    std::optional<MediaReader> reader;
    open_ok(dir.file("cfr.mp4"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(reader->seek_us(10'000'000).ok());
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);

    // The decoder was drained; a seek must make it usable again.
    expect_frame_at(*reader, 120'000, 100'000, 100'000, kGreen, 40);
    while (next(*reader, 8, 8, frame) == ReadStatus::Frame) {
    }
    expect_frame_at(*reader, 0, 0, 100'000, kRed, 40);  // after reading to the end
}

VGLYPH_TEST(mp4_seek_respects_variable_frame_durations) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const auto frames = mp4_frames({0, 100, 150, 400}, {100, 50, 250, 100},
                                   {kRed, kGreen, kBlue, kWhite}, 32, 32);
    VGLYPH_CHECK(fixture_ok(write_mp4(dir.file("vfr.mp4"), 32, 32, frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("vfr.mp4"), reader);
    if (!reader) {
        return;
    }
    expect_frame_at(*reader, 120'000, 100'000, 50'000, kGreen, 40);
    expect_frame_at(*reader, 399'999, 150'000, 250'000, kBlue, 40);  // the long frame still covers it
    expect_frame_at(*reader, 400'000, 400'000, 100'000, kWhite, 40);
}

VGLYPH_TEST(seek_rejects_a_negative_target) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(write_cfr_mp4(dir.file("cfr.mp4")));
    std::optional<MediaReader> reader;
    open_ok(dir.file("cfr.mp4"), reader);
    if (!reader) {
        return;
    }
    const vglyph::Status s = reader->seek_us(-1);
    VGLYPH_CHECK(!s.ok() && s.error().code == ErrorCode::InvalidArgument);
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame);  // the reader is untouched
    VGLYPH_CHECK(frame.pts_us == 0);
}

VGLYPH_TEST(gif_seek_returns_the_frame_covering_the_target) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::vector<GifFrame> gif_frames{{0, 20}, {1, 0}, {2, 5}};  // [0,200) [200,300) [300,350) ms
    VGLYPH_CHECK(write_file(dir.file("a.gif"),
                            make_gif(4, 4, {kRed, kGreen, kBlue, kWhite}, gif_frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.gif"), reader);
    if (!reader) {
        return;
    }
    expect_frame_at(*reader, 250'000, 200'000, 100'000, kGreen, 2);
    expect_frame_at(*reader, 340'000, 300'000, 50'000, kBlue, 2);
    expect_frame_at(*reader, 0, 0, 200'000, kRed, 2);
}

// Browsers play a delay of 10 ms or less (1 cs, which FFmpeg passes through) as 100 ms.
VGLYPH_TEST(gif_delays_of_10_ms_or_less_become_100_ms) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::vector<GifFrame> gif_frames{{0, 1}, {1, 2}, {2, 1}};  // 1 cs, 2 cs, 1 cs
    VGLYPH_CHECK(write_file(dir.file("a.gif"),
                            make_gif(4, 4, {kRed, kGreen, kBlue, kWhite}, gif_frames)));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.gif"), reader);
    if (!reader) {
        return;
    }
    // The timeline is the sum of the clamped delays: 2 cs is a real 20 ms and stays.
    const std::array<std::int64_t, 3> pts_us{0, 100'000, 120'000};
    const std::array<std::int64_t, 3> duration_us{100'000, 20'000, 100'000};
    VideoFrame frame;
    for (std::size_t i = 0; i < 3; ++i) {
        VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::Frame);
        VGLYPH_CHECK(frame.pts_us == pts_us[i]);
        VGLYPH_CHECK(frame.duration_us == duration_us[i]);
    }
    VGLYPH_CHECK(next(*reader, 4, 4, frame) == ReadStatus::EndOfStream);

    // Seeking uses the same timeline.
    expect_frame_at(*reader, 110'000, 100'000, 20'000, kGreen, 2);
    expect_frame_at(*reader, 150'000, 120'000, 100'000, kBlue, 2);
    expect_frame_at(*reader, 0, 0, 100'000, kRed, 2);
}

VGLYPH_TEST(png_seek_starts_over_from_the_beginning) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    VGLYPH_CHECK(fixture_ok(write_png(dir.file("a.png"), 4, 4, solid_rgb(4, 4, kRed))));
    std::optional<MediaReader> reader;
    open_ok(dir.file("a.png"), reader);
    if (!reader) {
        return;
    }
    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::Frame);
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::EndOfStream);
    expect_frame_at(*reader, 0, 0, 0, kRed, 2);  // reopened; the single frame is back
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);
    VGLYPH_CHECK(reader->seek_us(1).ok());  // a still has nothing at 1 us
    VGLYPH_CHECK(next(*reader, 2, 2, frame) == ReadStatus::EndOfStream);
}

VGLYPH_TEST(set_media_log_quiet_silences_ffmpeg) {
    av_log_set_level(AV_LOG_INFO);
    vglyph::set_media_log_quiet();
    VGLYPH_CHECK(av_log_get_level() == AV_LOG_QUIET);
}

// ---- Extreme timestamps -------------------------------------------------------

VGLYPH_TEST(checked_add_and_sub_stop_at_the_int64_limits) {
    std::int64_t out = 7;
    VGLYPH_CHECK(!vglyph::checked_add(INT64_MAX, 1, out));
    VGLYPH_CHECK(!vglyph::checked_add(INT64_MIN, -1, out));
    VGLYPH_CHECK(!vglyph::checked_sub(INT64_MIN, 1, out));
    VGLYPH_CHECK(!vglyph::checked_sub(INT64_MAX, -1, out));
    VGLYPH_CHECK(!vglyph::checked_sub(0, INT64_MIN, out));
    VGLYPH_CHECK(out == 7);  // untouched on failure
    VGLYPH_CHECK(vglyph::checked_add(INT64_MIN, INT64_MAX, out) && out == -1);
    VGLYPH_CHECK(vglyph::checked_add(INT64_MAX, 0, out) && out == INT64_MAX);
    VGLYPH_CHECK(vglyph::checked_sub(-1, INT64_MIN, out) && out == INT64_MAX);
    VGLYPH_CHECK(vglyph::checked_sub(INT64_MIN, INT64_MIN, out) && out == 0);
}

VGLYPH_TEST(frame_times_outside_the_bound_are_decode_errors) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::int64_t last_ok_ms = vglyph::kMaxFrameTimeUs / 1000;
    // The last millisecond inside the bound, the first one outside it, and one
    // that does not even fit in 64-bit microseconds.
    for (const std::int64_t second_ms :
         {last_ok_ms, last_ok_ms + 1, std::int64_t{9'300'000'000'000'000}}) {
        const fs::path path = dir.file("far.mkv");
        std::vector<FixtureFrame> frames(2);
        frames[0] = FixtureFrame{solid_rgb(8, 8, kRed), 0, 100};
        frames[1] = FixtureFrame{solid_rgb(8, 8, kRed), second_ms, 100};
        vglyph_test::FixtureSpec spec;
        spec.codec_id = AV_CODEC_ID_PNG;  // unlike video encoders, takes any gap between frames
        spec.pix_fmt = AV_PIX_FMT_RGB24;
        spec.width = 8;
        spec.height = 8;
        spec.time_base = AVRational{1, 1000};
        VGLYPH_CHECK(fixture_ok(vglyph_test::write_ffmpeg_fixture(path, spec, frames)));

        auto opened = MediaReader::open(path);
        VGLYPH_CHECK(opened.ok());
        MediaReader* reader = opened.value_if();
        if (reader == nullptr) {
            return;
        }
        VideoFrame frame;
        VGLYPH_CHECK(reader->read_frame(8, 8, frame, Rgb{}).ok());
        const auto second = reader->read_frame(8, 8, frame, Rgb{});
        if (second_ms == last_ok_ms) {
            VGLYPH_CHECK(second.ok() && frame.pts_us == last_ok_ms * 1000);
        } else {
            VGLYPH_CHECK(second.error_if() != nullptr &&
                         second.error_if()->code == ErrorCode::DecodeError);
        }
    }
}

// ---- MPEG-TS seeking ----------------------------------------------------------

// The demuxer can only seek to a byte position, so it often lands between two
// keyframes (here every 12th frame) and the reader has to seek again.
VGLYPH_TEST(ts_seek_returns_the_frame_covering_the_target) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    const std::array<Rgb, 3> colors{kRed, kGreen, kBlue};
    // An MPEG-TS clock is 33 bits wide, so times just below its end are read as
    // negative ones: an ordinary file whose stream starts before 0.
    for (const std::int64_t first_pts : {std::int64_t{0}, std::int64_t{2'386'000}}) {
        const fs::path path = dir.file("seek.ts");
        std::vector<FixtureFrame> frames(40);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            frames[i] = FixtureFrame{solid_rgb(32, 32, colors[i % colors.size()]),
                                     first_pts + static_cast<std::int64_t>(i), 1};
        }
        vglyph_test::FixtureSpec spec;
        spec.codec_id = AV_CODEC_ID_MPEG2VIDEO;
        spec.pix_fmt = AV_PIX_FMT_YUV420P;
        spec.width = 32;
        spec.height = 32;
        spec.time_base = AVRational{1, 25};
        VGLYPH_CHECK(fixture_ok(vglyph_test::write_ffmpeg_fixture(path, spec, frames)));

        AVFormatContext* raw = nullptr;  // the wrapped case means nothing unless the start is negative
        VGLYPH_CHECK(avformat_open_input(&raw, path.string().c_str(), nullptr, nullptr) >= 0);
        if (raw == nullptr) {
            return;
        }
        VGLYPH_CHECK(avformat_find_stream_info(raw, nullptr) >= 0);
        VGLYPH_CHECK(raw->nb_streams == 1 && (raw->streams[0]->start_time < 0) == (first_pts > 0));
        avformat_close_input(&raw);

        std::optional<MediaReader> reader;
        open_ok(path, reader);
        if (!reader) {
            return;
        }
        expect_frame_at(*reader, 100'000, 80'000, 40'000, kBlue, 40);       // before the 2nd keyframe
        expect_frame_at(*reader, 1'000'000, 1'000'000, 40'000, kGreen, 40);  // between keyframes
        expect_frame_at(*reader, 1'560'000, 1'560'000, 40'000, kRed, 40);    // no keyframe after it
        expect_frame_at(*reader, 0, 0, 40'000, kRed, 40);

        VideoFrame frame;
        VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame && frame.pts_us == 40'000);

        VGLYPH_CHECK(reader->seek_us(10'000'000).ok());
        VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);
        VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::EndOfStream);
        expect_frame_at(*reader, 0, 0, 40'000, kRed, 40);
    }
}

// Keyframes at 0 and 16 s only. A mislanded seek is repeated 1 s and then 12 s
// before the target, and the file is reopened only when neither reaches a keyframe.
// The result is the same on every path, so this checks the frames, not the path;
// the comments name the path each target took when the test was written.
VGLYPH_TEST(ts_seek_retries_further_back_before_reopening) {
    const TempDir dir;
    VGLYPH_CHECK(dir.ok());
    // Every frame is the same picture: any change would make the encoder start a
    // new group of pictures, and this test needs the long one. The frame times tell
    // which frame a seek returned.
    std::vector<FixtureFrame> frames(600);  // 24 s at 25 fps
    for (std::size_t i = 0; i < frames.size(); ++i) {
        frames[i] = FixtureFrame{solid_rgb(32, 32, kGreen), static_cast<std::int64_t>(i), 1};
    }
    vglyph_test::FixtureSpec spec;
    spec.codec_id = AV_CODEC_ID_MPEG2VIDEO;
    spec.pix_fmt = AV_PIX_FMT_YUV420P;
    spec.width = 32;
    spec.height = 32;
    spec.time_base = AVRational{1, 25};
    spec.gop_size = 400;  // keyframes at frames 0 and 400 (16 s)
    VGLYPH_CHECK(fixture_ok(vglyph_test::write_ffmpeg_fixture(dir.file("gop.ts"), spec, frames)));

    std::optional<MediaReader> reader;
    open_ok(dir.file("gop.ts"), reader);
    if (!reader) {
        return;
    }
    expect_frame_at(*reader, 16'500'000, 16'480'000, 40'000, kGreen, 40);  // 1 s back
    expect_frame_at(*reader, 23'000'000, 23'000'000, 40'000, kGreen, 40);  // 12 s back
    expect_frame_at(*reader, 15'000'000, 15'000'000, 40'000, kGreen, 40);  // reopened
    expect_frame_at(*reader, 0, 0, 40'000, kGreen, 40);

    VideoFrame frame;
    VGLYPH_CHECK(next(*reader, 8, 8, frame) == ReadStatus::Frame && frame.pts_us == 40'000);
}

VGLYPH_TEST_MAIN()
