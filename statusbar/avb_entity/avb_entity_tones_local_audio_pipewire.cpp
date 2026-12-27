// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones program playing to PipeWire, and capturing from it: statusbar-avb-tones-pipewire.
//
// Output: the entity's media thread hands each packet's audio to a ChannelFold and then to a
// rate-matched ring (audio_pipewire's PipewirePlayback). PipeWire's data thread takes it from the
// ring at the sink's pace, and its resampler is steered so the ring holds its fill: the entity's
// media clock and the sink's clock are two clocks.
//
// Input, with pipewire.capture: PipeWire's data thread puts what a source records into a
// rate-matched ring (PipewireCapture), its resampler steered the same way. For each packet the
// entity's media thread pops the packet's frames from the ring, and a ChannelSpread adds them to
// the packet's tones (AvbEntityTones::set_local_input) before the AAF inputs are added. A ring that
// is not running gives silence, and counts it when it ran dry. Nothing is compensated: a captured
// sample goes out in the next packet made, at that packet's presentation time.
//
// The entity's packets are sent the same with PipeWire there, away, or gone and back.

#include "statusbar/audio/audio_rate_match_loop.hpp"
#include "statusbar/audio_pipewire/audio_pipewire.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_channel_fold.hpp"
#include "statusbar/avb_entity/avb_entity_channel_spread.hpp"
#include "statusbar/avb_entity/avb_entity_tones_local_audio.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <format>
#include <memory_resource>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

namespace {

using audio::PipewireCapture;
using audio::PipewirePlayback;
using audio::PipewireRateMatchedConfig;

/// How long after a start that failed the next is tried.
constexpr auto RETRY = std::chrono::seconds{5};

/// The graph cycle asked for, in milliseconds of audio: 1024 frames at 48 kHz.
constexpr double CYCLE_MS = 1024.0 / 48.0;

/// What a stream last said of itself, so a change is said once.
enum class Said : uint8_t
{
    nothing,
    playing,
    not_started,
};

/// @p ms milliseconds of audio at @p rate_hz, in frames. A fill is no more than
/// MAX_LOCAL_AUDIO_FILL_MS (its option's range), so the count is one an int32_t holds.
auto frames_of(double const ms, uint32_t const rate_hz) noexcept -> int32_t
{
    return static_cast<int32_t>((ms * static_cast<double>(rate_hz)) / 1000.0);
}

/// @p frames frames at @p rate_hz, in milliseconds.
auto ms_of(double const frames, uint32_t const rate_hz) noexcept -> double
{
    return (frames * 1000.0) / static_cast<double>(rate_hz);
}

/// How long a sample waits in a ring on average, in milliseconds: the fill held at the low point of
/// a cycle, @p target_frames, and half of the last cycle, @p cycle_frames, at @p rate_hz.
auto ring_wait_ms(double const target_frames, double const cycle_frames, uint32_t const rate_hz) noexcept -> double
{
    return ms_of(target_frames + (cycle_frames / 2.0), rate_hz);
}

/// The rate a ring steers its stream's resampler to, in parts per million off 1.
auto rate_ppm(audio::RateMatchedRingBase const& ring) noexcept -> double
{
    return (audio::rate_ratio(ring.rate()) - 1.0) * 1e6;
}

/// A PipeWire stream kept going from the program's main loop: started when it is not running, tried
/// again RETRY after a start that failed, and each change said once on stderr.
class Keeper
{
  public:
    /// @p what names the stream in what is said; @p detail is said when it starts.
    Keeper(std::string what, std::string detail)
        : what_{std::move(what)}
        , detail_{std::move(detail)}
    {}

    /// One look at @p now: @p running is whether the stream runs. One that does not is started by
    /// @p start, which stops what is left of it first and gives what came of the start.
    template <typename Start>
    void poll(sm::TimePoint const now, bool const running, Start&& start)
    {
        bool const too_soon = next_try_.has_value() && (now < *next_try_);
        if (running || too_soon) {
            return;
        }
        next_try_ = now + RETRY;
        note_stopped();
        note_start(std::forward<Start>(start)());
    }

  private:
    /// A stream that was playing said to have stopped.
    void note_stopped();
    /// What came of a start, said when it is news.
    void note_start(Status const& started);
    void say(Status const& started) const;

    std::string what_;
    std::string detail_;
    std::optional<sm::TimePoint> next_try_{};
    Said said_{Said::nothing};
};

void Keeper::note_stopped()
{
    if (said_ == Said::playing) {
        std::println(stderr, "{}: the stream stopped; starting it again", what_);
        said_ = Said::nothing;
    }
}

void Keeper::note_start(Status const& started)
{
    Said const news = started.has_value() ? Said::playing : Said::not_started;
    if (news != said_) {
        say(started);
    }
    said_ = news;
}

void Keeper::say(Status const& started) const
{
    if (started) {
        std::println(stderr, "{}: {}", what_, detail_);
        return;
    }
    std::println(
        stderr,
        "{}: not started ({}); the entity runs without it, and it is tried every {} s",
        what_,
        started.error().message(),
        RETRY.count());
}

/// The entity's audio played to a PipeWire sink.
class PipewireOutput
{
  public:
    PipewireOutput(AvbEntityTones& entity, ChannelFold fold, std::unique_ptr<PipewirePlayback> playback, std::string const& sink)
        : entity_{entity}
        , fold_{std::move(fold)}
        , playback_{std::move(playback)}
        , keeper_{"PipeWire output", std::format("{} channels to {}", fold_.outputs(), sink)}
    {}

    ~PipewireOutput();
    PipewireOutput(PipewireOutput const&) = delete;
    auto operator=(PipewireOutput const&) -> PipewireOutput& = delete;
    PipewireOutput(PipewireOutput&&) = delete;
    auto operator=(PipewireOutput&&) -> PipewireOutput& = delete;

    /// Have the entity tell this output its audio.
    [[nodiscard]] auto listen() -> Status
    {
        return entity_.set_on_output_audio(
            [this](std::span<float const> const audio, size_t const frames) { take(audio, frames); });
    }

    void poll(sm::TimePoint const now)
    {
        keeper_.poll(now, playback_->stream().is_running(), [this]() {
            playback_->stop();
            return playback_->start();
        });
    }
    void print_state() const;
    void stop() { playback_->stop(); }

  private:
    /// A packet's audio, folded and pushed. Media thread.
    void take(std::span<float const> audio, size_t frames) noexcept;
    void print_ring() const;
    void print_delay() const;

    AvbEntityTones& entity_;
    ChannelFold fold_;
    std::unique_ptr<PipewirePlayback> playback_;
    Keeper keeper_;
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

void PipewireOutput::print_ring() const
{
    auto const counts = playback_->ring().counts();
    auto const fill = playback_->ring().fill();
    std::println(
        stderr,
        "PipeWire output: {}  rate {:+.1f} ppm  fill {} ({} to {})  starts {} underruns {} too full {} dropped {} unfolded {}{}",
        playback_->stream().is_running() ? "playing" : "not playing",
        rate_ppm(playback_->ring()),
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
    double const ring_ms = ring_wait_ms(
        static_cast<double>(playback_->ring().plan().target_frames()),
        static_cast<double>(playback_->stream().timing().cycle_frames),
        entity_.sample_rate_hz());
    double const graph_ms = static_cast<double>(playback_->stream().timing().graph_delay.count()) / 1e6;
    std::println(
        stderr,
        "PipeWire output: an input's sample reaches the sink's device {:.1f} ms after its presentation time "
        "(handover {:+.3f}, ring {:.1f}, PipeWire {:.1f})",
        handover_ms + ring_ms + graph_ms,
        handover_ms,
        ring_ms,
        graph_ms);
}

void PipewireOutput::print_state() const
{
    print_ring();
    if ((playback_->stream().is_running()) && (playback_->ring().running())) {
        print_delay();
    }
}

/// A PipeWire source added to the entity's tones.
class PipewireInput
{
  public:
    PipewireInput(AvbEntityTones& entity, ChannelSpread spread, std::unique_ptr<PipewireCapture> capture, std::string const& source)
        : entity_{entity}
        , spread_{std::move(spread)}
        , capture_{std::move(capture)}
        , keeper_{
              "PipeWire input",
              std::format("{} channels from {}, onto the entity's {}", spread_.inputs(), source, spread_.outputs())}
    {}

    ~PipewireInput();
    PipewireInput(PipewireInput const&) = delete;
    auto operator=(PipewireInput const&) -> PipewireInput& = delete;
    PipewireInput(PipewireInput&&) = delete;
    auto operator=(PipewireInput&&) -> PipewireInput& = delete;

    /// Have the entity add this input to its tones.
    [[nodiscard]] auto listen() -> Status
    {
        return entity_.set_local_input([this](std::span<float> const audio, size_t const frames) { add(audio, frames); });
    }

    void poll(sm::TimePoint const now)
    {
        keeper_.poll(now, capture_->stream().is_running(), [this]() {
            capture_->stop();
            return capture_->start();
        });
    }
    void print_state() const;
    void stop() { capture_->stop(); }

  private:
    /// The packet's frames popped from the ring and added to @p audio. Media thread.
    void add(std::span<float> audio, size_t frames) noexcept;
    void print_ring() const;
    void print_age() const;

    AvbEntityTones& entity_;
    ChannelSpread spread_;
    std::unique_ptr<PipewireCapture> capture_;
    Keeper keeper_;
    std::atomic<uint64_t> unspread_{0};  ///< packets the spread did not take
};

PipewireInput::~PipewireInput()
{
    capture_->stop();
    // As for the output: the entity is stopped by now, and one still running refuses.
    (void)entity_.set_local_input({});
}

void PipewireInput::add(std::span<float> const audio, size_t const frames) noexcept
{
    auto const rooms = spread_.room(frames);
    if (rooms.empty()) {
        unspread_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // A ring that is not running fills the rooms with silence, and counts an underrun when it ran
    // dry; the silence is added and the packet goes out the same.
    (void)capture_->pop(rooms);
    if (!spread_.add_to(audio, frames)) {
        unspread_.fetch_add(1, std::memory_order_relaxed);
    }
}

void PipewireInput::print_ring() const
{
    auto const counts = capture_->ring().counts();
    auto const fill = capture_->ring().fill();
    std::println(
        stderr,
        "PipeWire input: {}  rate {:+.1f} ppm  fill {} ({} to {})  starts {} underruns {} too full {} dropped {} unspread {} "
        "clipped {}{}",
        capture_->stream().is_running() ? "capturing" : "not capturing",
        rate_ppm(capture_->ring()),
        fill.last,
        fill.lowest,
        fill.highest,
        counts.starts,
        counts.underruns,
        counts.too_full,
        counts.overruns,
        unspread_.load(std::memory_order_relaxed),
        entity_.local_input_clips(),
        capture_->stream().rate_refused() ? "  RATE REFUSED" : "");
}

void PipewireInput::print_age() const
{
    double const ring_ms = ring_wait_ms(
        static_cast<double>(capture_->ring().plan().target_frames()),
        static_cast<double>(capture_->stream().timing().cycle_frames),
        entity_.sample_rate_hz());
    double const graph_ms = static_cast<double>(capture_->stream().timing().graph_delay.count()) / 1e6;
    std::println(
        stderr,
        "PipeWire input: a sample the source's device took is in a packet made {:.1f} ms later (PipeWire {:.1f}, ring {:.1f})",
        graph_ms + ring_ms,
        graph_ms,
        ring_ms);
}

void PipewireInput::print_state() const
{
    print_ring();
    if ((capture_->stream().is_running()) && (capture_->ring().running())) {
        print_age();
    }
}

/// The output, and the input when there is one.
class PipewireLocalAudio final : public TonesLocalAudio
{
  public:
    PipewireLocalAudio(std::unique_ptr<PipewireOutput> output, std::unique_ptr<PipewireInput> input)
        : output_{std::move(output)}
        , input_{std::move(input)}
    {}

    void poll(sm::TimePoint now) override;
    void print_state() const override;
    void stop() override;

  private:
    std::unique_ptr<PipewireOutput> output_;
    std::unique_ptr<PipewireInput> input_;  ///< none without pipewire.capture
};

void PipewireLocalAudio::poll(sm::TimePoint const now)
{
    output_->poll(now);
    if (input_) {
        input_->poll(now);
    }
}

void PipewireLocalAudio::print_state() const
{
    output_->print_state();
    if (input_) {
        input_->print_state();
    }
}

void PipewireLocalAudio::stop()
{
    output_->stop();
    if (input_) {
        input_->stop();
    }
}

/// A rate-matched stream of @p channels channels holding @p fill_ms of audio, at @p entity's rate:
/// the library's own but for the rate, the channels, the fill and the cycle.
auto stream_config(uint32_t const channels, uint32_t const fill_ms, AvbEntityTones const& entity) -> PipewireRateMatchedConfig
{
    PipewireRateMatchedConfig config;
    config.match.sample_rate_hz = static_cast<int32_t>(entity.sample_rate_hz());
    config.match.channels = static_cast<int32_t>(channels);
    config.match.target_frames = frames_of(static_cast<double>(fill_ms), entity.sample_rate_hz());
    config.cycle_frames = static_cast<uint32_t>(frames_of(CYCLE_MS, entity.sample_rate_hz()));
    return config;
}

/// The playback's configuration from @p options, at @p entity's rate.
auto playback_config(TonesLocalAudioOptions const& options, AvbEntityTones const& entity) -> PipewireRateMatchedConfig
{
    auto config = stream_config(options.channels, options.fill_ms, entity);
    config.stream.node_name = options.node_name;
    config.stream.target = options.target;
    return config;
}

/// The capture's configuration from @p options, at @p entity's rate.
auto capture_config(TonesLocalAudioOptions const& options, AvbEntityTones const& entity) -> PipewireRateMatchedConfig
{
    auto config = stream_config(options.capture_channels, options.capture_fill_ms, entity);
    config.stream.node_name = options.node_name + "-capture";
    config.stream.target = options.capture_target;
    config.stream.capture_sink_monitor = options.capture_sink_monitor;
    return config;
}

/// What the input captures, as it is printed.
auto source_name(TonesLocalAudioOptions const& options) -> std::string
{
    if (options.capture_sink_monitor) {
        return options.capture_target.empty() ? std::string{"what the default sink plays"}
                                              : std::format("what {} plays", options.capture_target);
    }
    return options.capture_target.empty() ? std::string{"the default source"} : options.capture_target;
}

/// The fold of @p entity's channels onto the output's.
auto fold_of(TonesLocalAudioOptions const& options, AvbEntityTones const& entity) -> StatusValue<ChannelFold>
{
    return ChannelFold::create(
        ChannelFoldConfig{
            .inputs = entity.channels(),
            .outputs = options.channels,
            .max_frames = entity.samples_per_packet() + 1,  // a packet the media clock lengthens
        },
        std::pmr::get_default_resource());
}

/// The spread of the input's channels onto @p entity's.
auto spread_of(TonesLocalAudioOptions const& options, AvbEntityTones const& entity) -> StatusValue<ChannelSpread>
{
    return ChannelSpread::create(
        ChannelSpreadConfig{
            .inputs = options.capture_channels,
            .outputs = entity.channels(),
            .max_frames = entity.samples_per_packet() + 1,  // a packet the media clock lengthens
        },
        std::pmr::get_default_resource());
}

/// @p made, once the entity has been told of it (its listen()).
template <typename Made>
auto listening(std::unique_ptr<Made> made) -> StatusValue<std::unique_ptr<Made>>
{
    if (auto const listened = made->listen(); !listened) {
        return failure(listened.error());
    }
    return success(std::move(made));
}

/// The output from @p options, with @p entity telling it its audio.
auto make_output(TonesLocalAudioOptions const& options, AvbEntityTones& entity) -> StatusValue<std::unique_ptr<PipewireOutput>>
{
    auto fold = fold_of(options, entity);
    if (!fold) {
        return failure(fold.error());
    }
    auto playback = PipewirePlayback::create(playback_config(options, entity));
    if (!playback) {
        return failure(playback.error());
    }
    std::string const sink = options.target.empty() ? std::string{"the default sink"} : options.target;
    return listening(std::make_unique<PipewireOutput>(entity, std::move(*fold), std::move(*playback), sink));
}

/// The input from @p options, with @p entity adding it to its tones; none without pipewire.capture.
auto make_input(TonesLocalAudioOptions const& options, AvbEntityTones& entity) -> StatusValue<std::unique_ptr<PipewireInput>>
{
    if (!options.capture) {
        return success(std::unique_ptr<PipewireInput>{});
    }
    auto spread = spread_of(options, entity);
    if (!spread) {
        return failure(spread.error());
    }
    auto capture = PipewireCapture::create(capture_config(options, entity));
    if (!capture) {
        return failure(capture.error());
    }
    return listening(std::make_unique<PipewireInput>(entity, std::move(*spread), std::move(*capture), source_name(options)));
}

void add_output_args(args::ArgumentSpecs& specs, TonesLocalAudioOptions& options)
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
        [&options](auto v) {
            options.fill_ms = option_in_range(options.option_range, "pipewire.fill_ms", v, 0, MAX_LOCAL_AUDIO_FILL_MS);
        });
    specs.add<std::string>(
        "pipewire.node_name",
        "The name other PipeWire programs show for the stream; the capture's has -capture after it",
        options.node_name,
        [&options](auto v) { options.node_name = v; });
}

void add_capture_args(args::ArgumentSpecs& specs, TonesLocalAudioOptions& options)
{
    specs.add<bool>(
        "pipewire.capture",
        "Capture from PipeWire and add what is captured to the tones, at unity, on the entity's outputs and the sink alike",
        options.capture,
        [&options](auto v) { options.capture = v; });
    specs.add<uint32_t>(
        "pipewire.capture_channels",
        "Channels captured; they are spread onto the entity's channels, so each has content "
        "(stereo puts left on the even channels and right on the odd)",
        options.capture_channels,
        [&options](auto v) { options.capture_channels = v; });
    specs.add<std::string>(
        "pipewire.capture_target",
        "The node.name of the PipeWire source captured, as wpctl inspect shows it; empty for the default source",
        options.capture_target,
        [&options](auto v) { options.capture_target = v; });
    specs.add<uint32_t>(
        "pipewire.capture_fill_ms",
        "Milliseconds of audio held between PipeWire and the entity, which cover a late wake of either",
        options.capture_fill_ms,
        [&options](auto v) {
            options.capture_fill_ms =
                option_in_range(options.option_range, "pipewire.capture_fill_ms", v, 0, MAX_LOCAL_AUDIO_FILL_MS);
        });
    specs.add<bool>(
        "pipewire.capture_sink_monitor",
        "Capture what a sink plays in place of a source: pipewire.capture_target names the sink, empty for the default one",
        options.capture_sink_monitor,
        [&options](auto v) { options.capture_sink_monitor = v; });
}

}  // namespace

auto tones_program_name() noexcept -> char const*
{
    return "statusbar-avb-tones-pipewire";
}

auto tones_local_audio_summary() noexcept -> char const*
{
    return "\nWhat the entity's outputs carry is also played to a PipeWire sink, on every channel of it. With "
           "--pipewire.capture,\nwhat PipeWire captures is added to the tones.";
}

void add_tones_local_audio_args(args::ArgumentSpecs& specs, TonesLocalAudioOptions& options)
{
    add_output_args(specs, options);
    add_capture_args(specs, options);
}

auto make_tones_local_audio(TonesLocalAudioOptions const& options, AvbEntityTones& entity)
    -> StatusValue<std::unique_ptr<TonesLocalAudio>>
{
    auto output = make_output(options, entity);
    if (!output) {
        return failure(output.error());
    }
    auto input = make_input(options, entity);
    if (!input) {
        return failure(input.error());
    }
    return success(std::unique_ptr<TonesLocalAudio>{std::make_unique<PipewireLocalAudio>(std::move(*output), std::move(*input))});
}

}  // namespace statusbar::avb_entity
