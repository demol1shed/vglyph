// Developer benchmark for the SPEC section 9 targets: times the path `vglyph
// play` runs (decode + scale, convert, format) without a terminal or pacing.
//
//   vglyph-bench video <file> [play options]
//   vglyph-bench still <file> [play options]
//
// The grid is 160 columns unless -w is given.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <vector>

#include "args.hpp"
#include "player.hpp"
#include "vglyph/convert.hpp"
#include "vglyph/media_reader.hpp"

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kTargetCols = 160;
constexpr int kStillRuns = 5;

[[nodiscard]] double ms_between(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

[[nodiscard]] int fail(const vglyph::Error& error) {
    std::cerr << "vglyph-bench: " << error.detail << '\n';
    return 1;
}

// Time spent in each stage, summed over the frames of one run.
struct Totals {
    std::uint64_t frames = 0;
    std::uint64_t bytes = 0;  // printed, so the formatting cannot be optimized away
    double decode_ms = 0.0;   // for a still, includes opening the file
    double convert_ms = 0.0;
    double format_ms = 0.0;
    vglyph::GridSize grid;
};

// Opens the file and runs every frame (or only the first) through the pipeline.
[[nodiscard]] vglyph::Result<Totals> run_once(const vglyph::cli::CliOptions& options,
                                              bool first_frame_only) {
    Clock::time_point start = Clock::now();
    vglyph::Result<vglyph::MediaReader> opened = vglyph::MediaReader::open(options.input);
    vglyph::MediaReader* reader = opened.value_if();
    if (reader == nullptr) {
        return *opened.error_if();
    }
    const vglyph::Result<vglyph::GridSize> grid = vglyph::compute_grid(
        reader->info().src_width, reader->info().src_height, options.config);
    if (grid.value_if() == nullptr) {
        return *grid.error_if();
    }

    Totals totals;
    totals.grid = *grid.value_if();
    vglyph::VideoFrame video;
    vglyph::AsciiFrame ascii;
    vglyph::cli::FrameWriter writer;
    if (!first_frame_only) {
        start = Clock::now();  // opening is not part of the frame rate
    }
    do {
        const vglyph::Result<vglyph::ReadStatus> read = reader->read_frame(
            totals.grid.sample_w, totals.grid.sample_h, video, options.config.bg_color);
        if (read.value_if() == nullptr) {
            return *read.error_if();
        }
        const Clock::time_point decoded = Clock::now();
        totals.decode_ms += ms_between(start, decoded);
        if (*read.value_if() == vglyph::ReadStatus::EndOfStream) {
            break;
        }

        if (const vglyph::Status s = vglyph::convert(video.rgb24, video.width, video.height,
                                                     options.config, ascii);
            !s.ok()) {
            return s.error();
        }
        const Clock::time_point converted = Clock::now();
        const vglyph::Result<std::string_view> bytes = writer.render(ascii);
        if (bytes.value_if() == nullptr) {
            return *bytes.error_if();
        }
        start = Clock::now();
        totals.convert_ms += ms_between(decoded, converted);
        totals.format_ms += ms_between(converted, start);
        totals.bytes += bytes.value_if()->size();
        ++totals.frames;
    } while (!first_frame_only);
    return totals;
}

void print_grid(const vglyph::GridSize& grid) {
    std::cout << "grid: " << grid.cols << 'x' << grid.rows << '\n';
}

[[nodiscard]] int bench_video(const vglyph::cli::CliOptions& options) {
    const vglyph::Result<Totals> result = run_once(options, false);
    const Totals* t = result.value_if();
    if (t == nullptr) {
        return fail(*result.error_if());
    }
    if (t->frames == 0) {
        std::cerr << "vglyph-bench: no frames\n";
        return 1;
    }
    const double frames = static_cast<double>(t->frames);
    const double wall_ms = t->decode_ms + t->convert_ms + t->format_ms;
    print_grid(t->grid);
    std::cout << "frames: " << t->frames << '\n'
              << "bytes: " << t->bytes << '\n'
              << "wall_s: " << wall_ms / 1000.0 << '\n'
              << "fps: " << frames * 1000.0 / wall_ms << '\n'
              << "decode_scale_ms_per_frame: " << t->decode_ms / frames << '\n'
              << "convert_ms_per_frame: " << t->convert_ms / frames << '\n'
              << "format_ms_per_frame: " << t->format_ms / frames << '\n';
    return 0;
}

// Reports the fastest of several cold conversions, each opening the file anew.
[[nodiscard]] int bench_still(const vglyph::cli::CliOptions& options) {
    Totals best;
    for (int i = 0; i < kStillRuns; ++i) {
        const vglyph::Result<Totals> result = run_once(options, true);
        const Totals* t = result.value_if();
        if (t == nullptr) {
            return fail(*result.error_if());
        }
        if (i == 0) {
            best = *t;
            continue;
        }
        best.decode_ms = std::min(best.decode_ms, t->decode_ms);
        best.convert_ms = std::min(best.convert_ms, t->convert_ms);
        best.format_ms = std::min(best.format_ms, t->format_ms);
    }
    print_grid(best.grid);
    std::cout << "bytes: " << best.bytes << '\n'
              << "open_decode_scale_ms: " << best.decode_ms << '\n'
              << "convert_ms: " << best.convert_ms << '\n'
              << "format_ms: " << best.format_ms << '\n';
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    vglyph::set_media_log_quiet();

    const std::string_view mode = argc > 1 ? std::string_view(argv[1]) : std::string_view();
    if (mode != "video" && mode != "still") {
        std::cerr << "usage: vglyph-bench video|still <file> [play options]\n";
        return 2;
    }

    // The options are those of `vglyph play`, parsed and validated by the CLI.
    std::vector<std::string_view> args{"play"};
    args.insert(args.end(), argv + 2, argv + argc);
    vglyph::Result<vglyph::cli::CliOptions> parsed = vglyph::cli::parse_args(args);
    vglyph::cli::CliOptions* options = parsed.value_if();
    if (options == nullptr || options->command != vglyph::cli::Command::Play) {
        std::cerr << "vglyph-bench: "
                  << (options == nullptr ? parsed.error_if()->detail : "bad options") << '\n';
        return 2;
    }
    if (!options->width_given) {
        options->config.target_cols = kTargetCols;
    }

    std::cout << std::fixed << std::setprecision(3);
    const int code = mode == "video" ? bench_video(*options) : bench_still(*options);
    return std::cout.flush() ? code : 1;
}
