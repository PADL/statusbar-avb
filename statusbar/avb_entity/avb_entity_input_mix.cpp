// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_input_mix.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace statusbar::avb_entity {

namespace {

/// @p ns of a sample period at @p sample_rate_hz, as samples, to the nearest.
auto frames_of(uint64_t const ns, uint32_t const sample_rate_hz) noexcept -> int64_t
{
    return std::llround(static_cast<double>(ns) * static_cast<double>(sample_rate_hz) / 1e9);
}

/// A quarter of a sample period at @p sample_rate_hz, in ns: how far a phase may move by default.
auto quarter_period_ns(uint32_t const sample_rate_hz) noexcept -> int64_t
{
    return sample_rate_hz == 0 ? 0 : std::llround(1e9 / (4.0 * static_cast<double>(sample_rate_hz)));
}

/// The phase of presentation time @p at against @p clock's grid: how far it lies from the sample
/// the grid presents nearest it, either way.
auto phase_of(ptpclient::MediaClockGenerator const& clock, ptpclient::MediaClockGenerator::TimePoint const at) noexcept
    -> realtime::Nanoseconds
{
    return at - clock.presentation_for(static_cast<uint64_t>(clock.index_for(at)));
}

void store_max(std::atomic<int32_t>& at, int32_t const value) noexcept
{
    if (value > at.load(std::memory_order_relaxed)) {
        at.store(value, std::memory_order_relaxed);
    }
}

void store_min(std::atomic<int32_t>& at, int32_t const value) noexcept
{
    if (value < at.load(std::memory_order_relaxed)) {
        at.store(value, std::memory_order_relaxed);
    }
}

}  // namespace

InputMix::Lane::Lane(InputSpec const& input, size_t const window_frames, std::pmr::memory_resource* const resource)
    : spec{input}
    , buffer{input.channels, window_frames, resource}
    , read_room(static_cast<size_t>(input.channels) * MAX_BLOCK_FRAMES, 0.0F, resource)
{}

auto InputMix::aaf_input_count(StreamSpecs const& inputs) noexcept -> size_t
{
    return static_cast<size_t>(std::ranges::count(inputs, StreamKind::aaf, [](StreamSpec const& s) { return s.format.kind; }));
}

InputMix::InputMix(
    StreamSpecs const& inputs,
    size_t const output_channels,
    uint32_t const sample_rate_hz,
    Config const& config,
    std::pmr::memory_resource* const resource)
    : output_channels_{output_channels}
    , delay_frames_{frames_of(config.delay_ns, sample_rate_hz)}
    , lock_bound_ns_{config.lock_bound_ns != 0 ? static_cast<int64_t>(config.lock_bound_ns) : quarter_period_ns(sample_rate_hz)}
    , steady_blocks_{config.steady_blocks}
    , lanes_{aaf_input_count(inputs), resource}
    , mixed_(output_channels * MAX_BLOCK_FRAMES, 0.0F, resource)
{
    for (auto const& input : inputs) {
        if (input.format.kind == StreamKind::aaf) {
            auto const channels = static_cast<uint16_t>(std::min<size_t>(input.format.channels, MAX_CHANNELS));
            lanes_.emplace_back(InputSpec{.stream_index = input.index, .channels = channels}, config.window_frames, resource);
        }
    }
}

// --- RX side ---------------------------------------------------------------------------------

void InputMix::on_channel(
    size_t const input, uint8_t const channel, std::span<float const> const samples, avtp::Nanoseconds const pts) noexcept
{
    if (input >= lanes_.size()) {
        return;
    }
    auto& lane = lanes_[input];
    if (channel == 0) {
        begin_block(lane, samples.size(), pts);
    }
    if (lane.pending == nullptr || channel >= lane.spec.channels) {
        return;
    }
    gather(lane, channel, samples);
    if (channel + 1U == lane.spec.channels) {
        publish(lane);
    }
}

void InputMix::gather(Lane& lane, uint8_t const channel, std::span<float const> const samples) noexcept
{
    auto const row = std::span{lane.pending->samples}.subspan(channel * MAX_BLOCK_FRAMES, lane.pending->frames);
    auto const end = std::ranges::copy(samples.first(std::min(samples.size(), row.size())), row.begin()).out;
    std::fill(end, row.end(), 0.0F);
    lane.received = static_cast<uint8_t>(lane.received | (1U << channel));
}

void InputMix::begin_block(Lane& lane, size_t const frames, avtp::Nanoseconds const pts) noexcept
{
    if (lane.pending != nullptr) {
        publish(lane);  // its last channel never came: what came of it goes on
    }
    lane.pending = lane.pipe.claim();
    if (lane.pending == nullptr) {
        lane.counters.blocks_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    lane.pending->pts = pts;
    lane.pending->frames = static_cast<uint32_t>(std::min(frames, MAX_BLOCK_FRAMES));
    lane.received = 0;
}

void InputMix::publish(Lane& lane) noexcept
{
    for (size_t c = 0; c < lane.spec.channels; ++c) {
        if ((lane.received & (1U << c)) == 0) {
            std::ranges::fill(std::span{lane.pending->samples}.subspan(c * MAX_BLOCK_FRAMES, lane.pending->frames), 0.0F);
        }
    }
    lane.pipe.commit();
    lane.pending = nullptr;
}

// --- Media side ------------------------------------------------------------------------------

auto InputMix::mix(
    ptpclient::MediaClockGenerator const& clock,
    uint64_t const first_index,
    std::span<float const> const audio,
    size_t const frames) noexcept -> std::span<float const>
{
    if (lanes_.empty() || frames > MAX_BLOCK_FRAMES) {
        return audio;
    }
    follow(clock, static_cast<int64_t>(first_index) - delay_frames_);
    bool const mixed = mix_lanes(clock, audio, frames);
    read_at_ += static_cast<int64_t>(frames);
    return mixed ? finish(frames) : audio;
}

void InputMix::follow(ptpclient::MediaClockGenerator const& clock, int64_t const read_at) noexcept
{
    if (clock.step_count() != clock_steps_) {
        clock_steps_ = clock.step_count();
        aligned_ = false;
        std::ranges::for_each(lanes_, [this](Lane& lane) { lose_lock(lane); });
    }
    if (aligned_ && read_at == read_at_) {
        return;
    }
    std::ranges::for_each(lanes_, [read_at](Lane& lane) { lane.buffer.set_center_time(read_at); });
    read_at_ = read_at;
    aligned_ = true;
}

auto InputMix::mix_lanes(
    ptpclient::MediaClockGenerator const& clock, std::span<float const> const audio, size_t const frames) noexcept -> bool
{
    bool mixed = false;
    for (auto& lane : lanes_) {
        take_blocks(lane, clock);
        if (!read(lane, frames) || !lane.lock.playing) {
            continue;
        }
        if (!mixed) {
            std::ranges::copy(audio.first(std::min(audio.size(), frames * output_channels_)), mixed_.begin());
        }
        mixed = true;
        add(lane, frames);
    }
    return mixed;
}

void InputMix::take_blocks(Lane& lane, ptpclient::MediaClockGenerator const& clock) noexcept
{
    while (Block const* const block = lane.pipe.front()) {
        lane.counters.blocks.fetch_add(1, std::memory_order_relaxed);
        place(lane, *block, clock);
        lane.pipe.pop();
    }
}

// Each packet is placed on the grid with the input's reference phase taken off its presentation
// time, so the input's samples sit centred on the grid's: a talker on the same media clock keeps one
// phase, and its samples keep their places. How far the phase has moved from the reference is the
// lock check.
void InputMix::place(Lane& lane, Block const& block, ptpclient::MediaClockGenerator const& clock) noexcept
{
    // The stream's timeline is the gPTP time the media clock runs on.
    auto const pts = ptpclient::MediaClockGenerator::TimePoint{block.pts};
    if (!lane.lock.referenced) {
        lane.lock.reference = phase_of(clock, pts);
        lane.lock.referenced = true;
    }
    auto const on_grid = pts - lane.lock.reference;
    int64_t const index = clock.index_for(on_grid);
    check_lock(lane, on_grid - clock.presentation_for(static_cast<uint64_t>(index)));
    write(lane, block, index);
}

void InputMix::check_lock(Lane& lane, realtime::Nanoseconds const deviation) noexcept
{
    if (std::llabs(deviation.count()) > lock_bound_ns_) {
        lose_lock(lane);
        lane.counters.blocks_muted.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    lane.lock.steady = std::min(lane.lock.steady + 1U, steady_blocks_);
    lane.lock.playing = lane.lock.playing || lane.lock.steady >= steady_blocks_;
    lane.counters.locked.store(lane.lock.playing, std::memory_order_relaxed);
    lane.counters.blocks_muted.fetch_add(lane.lock.playing ? 0U : 1U, std::memory_order_relaxed);
}

void InputMix::lose_lock(Lane& lane) noexcept
{
    lane.counters.lock_losses.fetch_add(lane.lock.playing ? 1U : 0U, std::memory_order_relaxed);
    lane.lock = LockState{};  // the next packet is the new reference
    lane.counters.locked.store(false, std::memory_order_relaxed);
}

void InputMix::write(Lane& lane, Block const& block, int64_t const index) noexcept
{
    std::array<audio::InputAudioBuffer<float>, MAX_CHANNELS> from{};
    for (size_t c = 0; c < lane.spec.channels; ++c) {
        from[c].sample = std::span<float const>{block.samples}.subspan(c * MAX_BLOCK_FRAMES, block.frames);
    }
    lane.counters.frames_written.fetch_add(
        static_cast<itc::Count>(lane.buffer.write(index, std::span{from}.first(lane.spec.channels))), std::memory_order_relaxed);
    count_outside(lane, index, static_cast<int64_t>(block.frames));
}

// A frame before the read point came too late to play; one past the window too early to keep.
void InputMix::count_outside(Lane& lane, int64_t const index, int64_t const frames) noexcept
{
    int64_t const late = std::clamp<int64_t>(read_at_ - index, 0, frames);
    int64_t const window_end = read_at_ + static_cast<int64_t>(lane.buffer.capacity());
    int64_t const early = std::clamp<int64_t>((index + frames) - window_end, 0, frames);
    lane.counters.frames_late.fetch_add(static_cast<itc::Count>(late), std::memory_order_relaxed);
    lane.counters.frames_too_early.fetch_add(static_cast<itc::Count>(early), std::memory_order_relaxed);
    note_fill(lane, (index + frames) - read_at_);
}

void InputMix::note_fill(Lane& lane, int64_t const ahead_frames) noexcept
{
    auto const ahead = static_cast<int32_t>(
        std::clamp<int64_t>(ahead_frames, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
    if (!lane.filled) {
        lane.counters.fill_min.store(ahead, std::memory_order_relaxed);
        lane.counters.fill_max.store(ahead, std::memory_order_relaxed);
        lane.filled = true;
        return;
    }
    store_min(lane.counters.fill_min, ahead);
    store_max(lane.counters.fill_max, ahead);
}

auto InputMix::read(Lane& lane, size_t const frames) noexcept -> bool
{
    std::array<audio::OutputAudioBuffer<float>, MAX_CHANNELS> into{};
    for (size_t c = 0; c < lane.spec.channels; ++c) {
        into[c].sample = std::span<float>{lane.read_room}.subspan(c * MAX_BLOCK_FRAMES, frames);
    }
    auto const result = lane.buffer.read(std::span{into}.first(lane.spec.channels));
    lane.counters.frames_raced.fetch_add(
        static_cast<itc::Count>(result.frames_dropped_racing + result.frames_stale), std::memory_order_relaxed);
    return result.frames_with_data > 0;
}

void InputMix::add(Lane const& lane, size_t const frames) noexcept
{
    size_t const channels = std::min<size_t>(lane.spec.channels, output_channels_);
    for (size_t c = 0; c < channels; ++c) {
        auto const from = std::span<float const>{lane.read_room}.subspan(c * MAX_BLOCK_FRAMES, frames);
        for (size_t i = 0; i < frames; ++i) {
            mixed_[(i * output_channels_) + c] += from[i] * INPUT_GAIN;
        }
    }
}

auto InputMix::finish(size_t const frames) noexcept -> std::span<float const>
{
    auto const out = std::span<float>{mixed_}.first(frames * output_channels_);
    itc::Count clipped = 0;
    for (float& sample : out) {
        clipped += std::abs(sample) > 1.0F ? 1U : 0U;
        sample = std::clamp(sample, -1.0F, 1.0F);
    }
    clips_.fetch_add(clipped, std::memory_order_relaxed);
    return out;
}

// --- Any thread ------------------------------------------------------------------------------

auto InputMix::counts(size_t const input) const noexcept -> InputCounts
{
    auto const& c = lanes_[input].counters;
    return InputCounts{
        .blocks = c.blocks.load(std::memory_order_relaxed),
        .blocks_dropped = c.blocks_dropped.load(std::memory_order_relaxed),
        .frames_written = c.frames_written.load(std::memory_order_relaxed),
        .frames_late = c.frames_late.load(std::memory_order_relaxed),
        .frames_too_early = c.frames_too_early.load(std::memory_order_relaxed),
        .frames_raced = c.frames_raced.load(std::memory_order_relaxed),
        .lock_losses = c.lock_losses.load(std::memory_order_relaxed),
        .blocks_muted = c.blocks_muted.load(std::memory_order_relaxed),
        .locked = c.locked.load(std::memory_order_relaxed),
        .fill_min = c.fill_min.load(std::memory_order_relaxed),
        .fill_max = c.fill_max.load(std::memory_order_relaxed)};
}

void InputMix::map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
{
    using nanoavb::MemoryKind;
    map.table(at, "inputs", lanes_, MemoryKind::model, "one for each of the model's AAF inputs; each holds its pipe of packets");
    map.table(at, "mixed packet", mixed_, MemoryKind::model, "floats: the output channels x a packet's frames");
    for (auto const& lane : lanes_) {
        map_lane(map, at, lane);
    }
}

void InputMix::map_lane(nanoavb::MemoryMap& map, std::string_view const at, Lane const& lane)
{
    auto const name = "input " + std::to_string(lane.spec.stream_index);
    auto const channels = static_cast<size_t>(lane.spec.channels);
    auto const frames = lane.buffer.capacity();
    map.block(
        at,
        name + " buffer",
        channels * (sizeof(std::pmr::vector<float>) + (frames * sizeof(float))),
        nanoavb::MemoryKind::model,
        "floats: the input's channels x the window's frames");
    map.block(
        at,
        name + " buffer slots",
        frames * audio::AudioPresentationQueueBase::SLOT_OCTETS,
        nanoavb::MemoryKind::model,
        "a state and a time for each frame of the window");
    map.table(
        at, name + " read room", lane.read_room, nanoavb::MemoryKind::model, "floats: the input's channels x a packet's frames");
}

}  // namespace statusbar::avb_entity
