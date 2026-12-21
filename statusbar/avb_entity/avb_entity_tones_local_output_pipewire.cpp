// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones program playing to PipeWire: statusbar-avb-tones-pipewire.
//
// The entity's media thread hands each packet's audio to a ChannelFold and then to a rate-matched
// ring (audio_pipewire's PipewirePlayback). PipeWire's data thread takes it from the ring at the
// sink's pace, and its resampler is steered so the ring holds its fill: the entity's media clock
// and the sink's clock are two clocks. The entity's packets are sent the same with PipeWire there,
// away, or gone and back.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio_pipewire/audio_pipewire.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_channel_fold.hpp"
#include "statusbar/avb_entity/avb_entity_tones_local_output.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <memory_resource>
#include <optional>
#include <print>
#include <span>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

namespace {

using audio::PipewirePlayback;
using audio::PipewireRateMatchedConfig;

/// How long after a start that failed the next is tried.
constexpr auto RETRY = std::chrono::seconds{5};

/// The graph cycle asked for, in milliseconds of audio: 1024 frames at 48 kHz.
constexpr double CYCLE_MS = 1024.0 / 48.0;

/// What the output last said of itself, so a change is said once.
enum class Said : uint8_t
{
    nothing,
    playing,
    not_started,
};

/// @p ms milliseconds of audio at @p rate_hz, in frames.
auto frames_of(double const ms, uint32_t const rate_hz) noexcept -> int32_t
{
    return static_cast<int32_t>((ms * static_cast<double>(rate_hz)) / 1000.0);
}

/// @p frames frames at @p rate_hz, in milliseconds.
auto ms_of(double const frames, uint32_t const rate_hz) noexcept -> double
{
    return (frames * 1000.0) / static_cast<double>(rate_hz);
}

class PipewireOutput final : public TonesLocalOutput
{
  public:
    PipewireOutput(AvbEntityTones& entity, ChannelFold fold, std::unique_ptr<PipewirePlayback> playback, std::string sink)
        : entity_{entity}
        , fold_{std::move(fold)}
        , playback_{std::move(playback)}
        , sink_{std::move(sink)}
    {}

    ~PipewireOutput() override;

    /// Have the entity tell this output its audio.
    [[nodiscard]] auto listen() -> Status
    {
        return entity_.set_on_output_audio(
            [this](std::span<float const> const audio, size_t const frames) { take(audio, frames); });
    }

    void poll(sm::TimePoint now) override;
    void print_state() const override;
    void stop() override { playback_->stop(); }

  private:
    /// A packet's audio, folded and pushed. Media thread.
    void take(std::span<float const> audio, size_t frames) noexcept;
    /// The stream started, a lost one cleared away first, and what came of it said when it is news.
    void start_again();
    void say(Status const& started) const;
    void print_ring() const;
    void print_delay() const;
    /// How long a sample waits in the ring on average, in milliseconds: the fill held at the low
    /// point of a cycle and half of the last cycle.
    [[nodiscard]] auto ring_wait_ms() const -> double;

    AvbEntityTones& entity_;
    ChannelFold fold_;
    std::unique_ptr<PipewirePlayback> playback_;
    std::string sink_;  ///< the sink played to, as it is printed
    std::optional<sm::TimePoint> next_try_{};
    Said said_{Said::nothing};
    std::atomic<uint64_t> unfolded_{0};  ///< packets the fold did not take
};

PipewireOutput::~PipewireOutput()
{
    playback_->stop();
    // The entity is stopped by now and lets go of this object. One still running refuses, and
    // nothing here can make it: the program ends the output after its entity.
    (void)entity_.set_on_output_audio({});
}

void PipewireOutput::take(std::span<float const> const audio, size_t const frames) noexcept
{
    auto const blocks = fold_.fold(audio, frames);
    if (blocks.empty()) {
        unfolded_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // A block the ring has no room for is dropped and counted by the ring; the packet goes out the same.
    (void)playback_->push(blocks);
}

void PipewireOutput::poll(sm::TimePoint const now)
{
    bool const too_soon = next_try_.has_value() && (now < *next_try_);
    if ((playback_->stream().is_running()) || too_soon) {
        return;
    }
    next_try_ = now + RETRY;
    start_again();
}

void PipewireOutput::start_again()
{
    if (said_ == Said::playing) {
        std::println(stderr, "PipeWire output: the stream stopped; starting it again");
        said_ = Said::nothing;
    }
    playback_->stop();
    auto const started = playback_->start();
    Said const news = started.has_value() ? Said::playing : Said::not_started;
    if (news != said_) {
        say(started);
    }
    said_ = news;
}

void PipewireOutput::say(Status const& started) const
{
    if (started) {
        std::println(stderr, "PipeWire output: {} channels to {}", fold_.outputs(), sink_);
        return;
    }
    std::println(
        stderr,
        "PipeWire output: not started ({}); the entity runs without it, and it is tried every {} s",
        started.error().message(),
        RETRY.count());
}

auto PipewireOutput::ring_wait_ms() const -> double
{
    auto const cycle = static_cast<double>(playback_->stream().timing().cycle_frames);
    auto const target = static_cast<double>(playback_->ring().plan().target_frames());
    return ms_of(target + (cycle / 2.0), entity_.sample_rate_hz());
}

void PipewireOutput::print_ring() const
{
    auto const counts = playback_->ring().counts();
    auto const fill = playback_->ring().fill();
    std::println(
        stderr,
        "PipeWire output: {}  rate {:+.1f} ppm  fill {} ({} to {})  starts {} underruns {} too full {} dropped {} unfolded {}{}",
        playback_->stream().is_running() ? "playing" : "not playing",
        (audio::rate_ratio(playback_->ring().rate()) - 1.0) * 1e6,
        fill.last,
        fill.lowest,
        fill.highest,
        counts.starts,
        counts.underruns,
        counts.too_full,
        counts.overruns,
        unfolded_.load(std::memory_order_relaxed),
        playback_->stream().rate_refused() ? "  RATE REFUSED" : "");
}

void PipewireOutput::print_delay() const
{
    auto const& config = entity_.config();
    // An input's sample is in the packet made one mix delay after its presentation time, less the
    // presentation offset the packet's own timestamp is ahead by (AvbEntityTones::process_packet).
    double const handover_ms =
        (static_cast<double>(config.input_mix_delay_ns) - static_cast<double>(effective_presentation_offset_ns(config))) / 1e6;
    double const graph_ms = static_cast<double>(playback_->stream().timing().graph_delay.count()) / 1e6;
    std::println(
        stderr,
        "PipeWire output: an input's sample reaches the sink's device {:.1f} ms after its presentation time "
        "(handover {:+.3f}, ring {:.1f}, PipeWire {:.1f})",
        handover_ms + ring_wait_ms() + graph_ms,
        handover_ms,
        ring_wait_ms(),
        graph_ms);
}

void PipewireOutput::print_state() const
{
    print_ring();
    if ((playback_->stream().is_running()) && (playback_->ring().running())) {
        print_delay();
    }
}

/// The ring and its loop from @p options, at @p rate_hz: the library's own but for the rate, the
/// channels and the fill.
auto match_config(TonesLocalOutputOptions const& options, uint32_t const rate_hz) -> audio::RateMatchConfig
{
    auto match = PipewireRateMatchedConfig{}.match;
    match.sample_rate_hz = static_cast<int32_t>(rate_hz);
    match.channels = static_cast<int32_t>(options.channels);
    match.target_frames = frames_of(static_cast<double>(options.fill_ms), rate_hz);
    return match;
}

/// The playback's configuration from @p options, at @p entity's rate.
auto playback_config(TonesLocalOutputOptions const& options, AvbEntityTones const& entity) -> PipewireRateMatchedConfig
{
    PipewireRateMatchedConfig config;
    config.match = match_config(options, entity.sample_rate_hz());
    config.cycle_frames = static_cast<uint32_t>(frames_of(CYCLE_MS, entity.sample_rate_hz()));
    config.stream.node_name = options.node_name;
    config.stream.target = options.target;
    return config;
}

/// The fold of @p entity's channels onto the output's.
auto fold_of(TonesLocalOutputOptions const& options, AvbEntityTones const& entity) -> StatusValue<ChannelFold>
{
    return ChannelFold::create(
        ChannelFoldConfig{
            .inputs = entity.channels(),
            .outputs = options.channels,
            .max_frames = entity.samples_per_packet() + 1,  // a packet the media clock lengthens
        },
        std::pmr::get_default_resource());
}

/// The output of @p fold and @p playback, with @p entity telling it its audio.
auto listening_output(
    TonesLocalOutputOptions const& options, AvbEntityTones& entity, ChannelFold fold, std::unique_ptr<PipewirePlayback> playback)
    -> StatusValue<std::unique_ptr<TonesLocalOutput>>
{
    std::string sink = options.target.empty() ? std::string{"the default sink"} : options.target;
    auto output = std::make_unique<PipewireOutput>(entity, std::move(fold), std::move(playback), std::move(sink));
    auto const listening = output->listen();
    if (!listening) {
        return failure(listening.error());
    }
    return success(std::unique_ptr<TonesLocalOutput>{std::move(output)});
}

}  // namespace

auto tones_program_name() noexcept -> char const*
{
    return "statusbar-avb-tones-pipewire";
}

auto tones_local_output_summary() noexcept -> char const*
{
    return "\nWhat the entity's outputs carry is also played to a PipeWire sink, on every channel of it.";
}

void add_tones_local_output_args(args::ArgumentSpecs& specs, TonesLocalOutputOptions& options)
{
    specs.add<uint32_t>(
        "pipewire.channels",
        "Channels of the PipeWire sink played to; the entity's channels are folded onto them, so each has content "
        "(a display takes 2, 6 or 8)",
        options.channels,
        [&options](auto v) { options.channels = v; });
    specs.add<std::string>(
        "pipewire.target",
        "The node.name of the PipeWire sink played to, as wpctl inspect shows it; empty for the default sink",
        options.target,
        [&options](auto v) { options.target = v; });
    specs.add<uint32_t>(
        "pipewire.fill_ms",
        "Milliseconds of audio held between the entity and PipeWire, which cover a late wake of either",
        options.fill_ms,
        [&options](auto v) { options.fill_ms = v; });
    specs.add<std::string>(
        "pipewire.node_name", "The name other PipeWire programs show for the stream", options.node_name, [&options](auto v) {
            options.node_name = v;
        });
}

auto make_tones_local_output(TonesLocalOutputOptions const& options, AvbEntityTones& entity)
    -> StatusValue<std::unique_ptr<TonesLocalOutput>>
{
    auto fold = fold_of(options, entity);
    if (!fold) {
        return failure(fold.error());
    }
    auto playback = PipewirePlayback::create(playback_config(options, entity));
    if (!playback) {
        return failure(playback.error());
    }
    return listening_output(options, entity, std::move(*fold), std::move(*playback));
}

}  // namespace statusbar::avb_entity
