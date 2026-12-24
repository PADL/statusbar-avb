#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_input_mix.hpp
/// @brief InputMix: the audio an entity's AAF inputs receive, added to the audio it sends, on the
/// one media clock both run on.
///
/// The talker of an input and this entity share a media clock: the talker follows this entity's CRF
/// output, this entity follows the talker's clock, or both follow one CRF stream. The input's
/// presentation times then fall on this entity's sample grid, and each received sample has a place
/// in the entity's own count of media clock samples (MediaClockGenerator::index_for()). Each input
/// keeps a presentation buffer (audio::AudioPresentationQueue) indexed by that count. The output's
/// sample m carries the input's sample m - D: D, a fixed delay, covers the time the input arrives
/// later than this entity makes its output (the output is made a presentation offset ahead, the
/// input arrives a little less ahead than that).
///
/// Nothing is resampled. A talker on another clock drifts across the grid; the phase of its
/// presentation times against the grid moves, and once it has moved more than a bound the input is
/// out of lock: muted, and counted, never slipped. It plays again once its phase has held still for
/// a while (Config::steady_blocks).
///
/// The listener hands each received packet one channel at a time (StreamTimedConsumeFn, on the RX
/// thread): on_channel() gathers them into a block in the next slot of a lock-free single-producer
/// single-consumer pipe, in place, and queues it. mix() runs on the media thread: it takes the queued blocks into the
/// buffers at their places on the grid, reads each buffer at m - D and adds what it reads to the
/// packet's audio, input channel c to output channel c, every input at INPUT_GAIN, then clamps the
/// sum to full scale and counts the samples it clamped. With no input to add, mix() hands back the
/// audio it was given, untouched.
///
/// Everything is sized at construction from what the model declares (the inputs and their channels)
/// and taken from the resource the entity gives; the buffers' slot states are the presentation
/// queue's own, from the heap. Library code: it is told the time (the media clock and its sample
/// indexes) and reads no clock.

#include "statusbar/audio/audio_presentation_queue.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/itc/itc_counter.hpp"
#include "statusbar/itc/itc_message_pipe.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <string_view>
#include <vector>

namespace statusbar::avb_entity {

class InputMix
{
  public:
    /// The channels of an input that are mixed: an input with more mixes its first eight.
    static constexpr size_t MAX_CHANNELS = 8;
    static_assert(MAX_CHANNELS <= 8, "Lane::received keeps a bit for each channel in 8 bits");
    /// The most frames a packet of a 96 kHz Class A stream carries: 12, and one more or less when a
    /// talker paces its media clock, with room to spare.
    static constexpr size_t MAX_BLOCK_FRAMES = 16;
    /// Packets queued between the RX side and the media side: 2 ms of a stream at 8000 a second,
    /// more than a reactor drains in one go.
    static constexpr size_t PIPE_BLOCKS = 16;
    /// Each input's samples are ducked by 6.02 dB before they are added: one half, a power of two,
    /// so the product is exact. Two entities that mix each other's streams then pass their own
    /// tones back at a quarter, and the loop dies away instead of adding up to a clamp.
    static constexpr float INPUT_GAIN = 0.5F;

    struct Config
    {
        /// D: how much later than it was presented an input sample is played, in nanoseconds.
        uint64_t delay_ns{1'000'000};
        /// How far past the read point (m - D) a sample may be placed: the buffer's frames.
        size_t window_frames{256};
        /// How far the phase of an input's presentation times against the grid may move before the
        /// input is out of lock, in nanoseconds; 0: a quarter of a sample period.
        uint64_t lock_bound_ns{0};
        /// Packets whose phase holds within the bound before an input out of lock plays again: 100 ms
        /// at 8000 a second.
        uint32_t steady_blocks{800};
    };

    /// One AAF input of the model: its STREAM_INPUT index and its channels.
    struct InputSpec
    {
        uint16_t stream_index{0};
        uint16_t channels{0};
    };

    /// What an input has seen. Any thread reads them. The counts are itc::Count, as wide as the
    /// build's STATUSBAR_COUNTER_BITS makes them; the fill is in frames.
    struct InputCounts
    {
        itc::Count blocks{0};            ///< packets taken from the pipe
        itc::Count blocks_dropped{0};    ///< packets the pipe had no room for
        itc::Count frames_written{0};    ///< frames placed in the buffer
        itc::Count frames_late{0};       ///< frames that came after their read point: played as silence
        itc::Count frames_too_early{0};  ///< frames past the buffer's window
        itc::Count frames_raced{0};      ///< frames the buffer lost to a writer it raced, or held stale
        itc::Count lock_losses{0};       ///< times the input's phase moved past the bound
        itc::Count blocks_muted{0};      ///< packets taken while the input was out of lock
        bool locked{false};              ///< whether the input plays now
        int32_t fill_min{0};             ///< fewest frames ahead of the read point a packet ended at
        int32_t fill_max{0};             ///< most frames ahead of the read point a packet ended at
    };

    /// The AAF inputs among the model's stream inputs @p inputs, mixed into @p output_channels
    /// channels at @p sample_rate_hz, with @p config, the room taken now from @p resource and none
    /// taken after.
    InputMix(
        StreamSpecs const& inputs,
        size_t output_channels,
        uint32_t sample_rate_hz,
        Config const& config,
        std::pmr::memory_resource* resource);

    InputMix(InputMix const&) = delete;
    auto operator=(InputMix const&) -> InputMix& = delete;
    InputMix(InputMix&&) = delete;
    auto operator=(InputMix&&) -> InputMix& = delete;
    ~InputMix() = default;

    /// How many of @p inputs are AAF: the inputs mixed.
    [[nodiscard]] static auto aaf_input_count(StreamSpecs const& inputs) noexcept -> size_t;

    /// Channel @p channel of a packet received on input @p input, its samples presented from
    /// @p pts on: the first sample's presentation time on the stream's timeline, as the listener
    /// hands it (StreamTimedConsumeFn), which is the gPTP time the media clock runs on. The input's
    /// last channel queues the packet. RX thread.
    void on_channel(size_t input, uint8_t channel, std::span<float const> samples, avtp::Nanoseconds pts) noexcept;
    /// on_channel() with the presentation time as a count of nanoseconds.
    void on_channel(size_t const input, uint8_t const channel, std::span<float const> const samples, int64_t const pts_ns) noexcept
    {
        on_channel(input, channel, samples, avtp::Nanoseconds{pts_ns});
    }

    /// The packet of @p frames frames that begins at media clock sample @p first_index, its audio
    /// @p audio (interleaved, the output channels): the inputs' samples first_index - D on added to
    /// it, clamped to full scale. @p clock is the media clock the packet was made on. The mixed
    /// audio, or @p audio itself when no input had a sample to add. Media thread.
    [[nodiscard]] auto mix(
        ptpclient::MediaClockGenerator const& clock, uint64_t first_index, std::span<float const> audio, size_t frames) noexcept
        -> std::span<float const>;

    /// The inputs mixed, in the model's order.
    [[nodiscard]] auto inputs() const noexcept -> size_t { return lanes_.size(); }
    /// Input @p input's STREAM_INPUT index.
    [[nodiscard]] auto stream_index(size_t input) const noexcept -> uint16_t { return lanes_[input].spec.stream_index; }
    /// What input @p input has seen. Any thread.
    [[nodiscard]] auto counts(size_t input) const noexcept -> InputCounts;
    /// Output samples clamped to full scale. Any thread.
    [[nodiscard]] auto clips() const noexcept -> itc::Count { return clips_.load(std::memory_order_relaxed); }
    /// D in samples.
    [[nodiscard]] auto delay_frames() const noexcept -> int64_t { return delay_frames_; }
    /// The phase bound in nanoseconds.
    [[nodiscard]] auto lock_bound_ns() const noexcept -> int64_t { return lock_bound_ns_; }

    /// Every part the mix holds (MemoryMap), under @p at.
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;

  private:
    /// One received packet, channel by channel: channel c's samples from samples[c * MAX_BLOCK_FRAMES].
    struct Block
    {
        avtp::Nanoseconds pts{0};
        uint32_t frames{0};
        std::array<float, MAX_CHANNELS * MAX_BLOCK_FRAMES> samples{};
    };

    /// How an input stands against the grid: its phase when it was last taken as steady, how long it
    /// has held since, and whether it plays. Media thread.
    struct LockState
    {
        realtime::Nanoseconds reference{0};
        bool referenced{false};
        uint32_t steady{0};
        bool playing{false};
    };

    /// What on_channel() and mix() count, for counts().
    struct Counters
    {
        std::atomic<itc::Count> blocks{0};
        std::atomic<itc::Count> blocks_dropped{0};
        std::atomic<itc::Count> frames_written{0};
        std::atomic<itc::Count> frames_late{0};
        std::atomic<itc::Count> frames_too_early{0};
        std::atomic<itc::Count> frames_raced{0};
        std::atomic<itc::Count> lock_losses{0};
        std::atomic<itc::Count> blocks_muted{0};
        std::atomic<bool> locked{false};
        std::atomic<int32_t> fill_min{0};
        std::atomic<int32_t> fill_max{0};
    };

    /// One input: its buffer, the pipe to it and the packet being gathered, what mix() reads into,
    /// its lock and its counters.
    struct Lane
    {
        Lane(InputSpec const& input, size_t window_frames, std::pmr::memory_resource* resource);

        InputSpec spec;
        audio::AudioPresentationQueue<float> buffer;
        itc::MessagePipe<Block, PIPE_BLOCKS, itc::Policy::Fifo> pipe{};
        /// The pipe's slot the packet being gathered goes into, claimed at its channel 0 and
        /// committed at its last; nullptr between packets, or when the pipe had no room.
        Block* pending{nullptr};
        /// The channels of the pending packet that came, a bit each.
        uint8_t received{0};
        /// Channel by channel, MAX_BLOCK_FRAMES each: what mix() reads the buffer into.
        std::pmr::vector<float> read_room;
        LockState lock{};
        bool filled{false};
        Counters counters{};
    };

    /// The media clock's re-anchors followed (a new one starts every input over) and the read point
    /// moved to @p read_at.
    void follow(ptpclient::MediaClockGenerator const& clock, int64_t read_at) noexcept;
    /// Every input's packets taken in and read; added to the packet's @p audio when one plays.
    /// Whether any did.
    [[nodiscard]] auto mix_lanes(ptpclient::MediaClockGenerator const& clock, std::span<float const> audio, size_t frames) noexcept
        -> bool;
    void begin_block(Lane& lane, size_t frames, avtp::Nanoseconds pts) noexcept;
    /// Channel @p channel's @p samples copied into the pending packet; frames it lacks are silent.
    static void gather(Lane& lane, uint8_t channel, std::span<float const> samples) noexcept;
    /// The pending packet queued, the channels that never came silent.
    static void publish(Lane& lane) noexcept;
    /// The read point of every buffer moved to @p read_at; the buffers cleared when it jumped.
    void align(int64_t read_at) noexcept;
    void take_blocks(Lane& lane, ptpclient::MediaClockGenerator const& clock) noexcept;
    void place(Lane& lane, Block const& block, ptpclient::MediaClockGenerator const& clock) noexcept;
    /// The input's phase, @p deviation from its reference, checked against the bound.
    void check_lock(Lane& lane, realtime::Nanoseconds deviation) noexcept;
    void lose_lock(Lane& lane) noexcept;
    /// @p block's frames written to the buffer from sample @p index on, and counted.
    void write(Lane& lane, Block const& block, int64_t index) noexcept;
    void count_outside(Lane& lane, int64_t index, int64_t frames) noexcept;
    void note_fill(Lane& lane, int64_t ahead) noexcept;
    static void map_lane(nanoavb::MemoryMap& map, std::string_view at, Lane const& lane);
    /// Lane @p lane's frames for this packet read into its room; whether any had a sample.
    [[nodiscard]] auto read(Lane& lane, size_t frames) noexcept -> bool;
    void add(Lane const& lane, size_t frames) noexcept;
    /// The mixed packet clamped to full scale: what mix() hands back.
    [[nodiscard]] auto finish(size_t frames) noexcept -> std::span<float const>;

    size_t output_channels_;
    int64_t delay_frames_;
    int64_t lock_bound_ns_;
    uint32_t steady_blocks_;
    nanoavb::ModelSlots<Lane> lanes_;
    /// The mixed packet, interleaved: the output channels x MAX_BLOCK_FRAMES.
    std::pmr::vector<float> mixed_;
    /// The media clock's re-anchors as last seen: a new one moves the grid, and the buffers start over.
    uint64_t clock_steps_{0};
    int64_t read_at_{0};
    bool aligned_{false};
    std::atomic<itc::Count> clips_{0};
};

}  // namespace statusbar::avb_entity
