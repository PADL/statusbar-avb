#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_bridge_lane.hpp
/// @brief BridgeLane — one direction of an entity that sends a stream input's audio out on a
/// stream output of another format (AvbEntityAm824AafBridge: AM824 in to AAF out, AAF in to
/// AM824 out).
///
/// The listener hands each received packet one channel at a time (StreamTimedConsumeFn). The
/// lane gathers the channels of a packet into one interleaved block of CHANNELS lanes, the ones a
/// packet does not carry left silent (an AAF input of 2 channels fills lanes 0 and 1), and queues
/// the block at its presentation time on a lock-free single-producer single-consumer pipe. A
/// packet's block is queued when the next packet's first channel comes.
///
/// The media thread takes the blocks whose presentation time has come into a FIFO of frames and
/// hands its talker exactly the frames of each tick (pull()). The output's timestamps are the
/// entity's media clock's, so the two sides meet only through the FIFO: with the input on the same
/// media clock the FIFO holds less than a packet; a talker on another clock fills or drains it.
/// The lane counts that as slips, rather than resample:
///   - an underrun: fewer frames than a tick needs once the stream has begun to play out and while
///     it still arrives; the rest is silence;
///   - an overrun: more than max_fill_frames waiting after a tick; the oldest are dropped down to it.
/// Nothing is counted while no stream arrives, nor before its first frames are due: the output is
/// silence.
///
/// Threading: on_channel() on the RX thread; pull() and the FIFO on the media thread; the counters
/// from any thread.

#include "statusbar/itc/itc_message_pipe.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <span>

namespace statusbar::avb_entity {

class BridgeLane
{
  public:
    /// The lanes of every block and of every frame pull() hands out.
    static constexpr size_t CHANNELS = 8;
    /// The most frames a packet carries: a Class A packet at 192 kHz.
    static constexpr size_t MAX_BLOCK_FRAMES = 24;
    /// Blocks queued between the RX and the media thread: 8 ms of packets at 8000 a second, past
    /// the 2 ms a presentation time leads by.
    static constexpr size_t PIPE_CAPACITY = 64;
    /// The FIFO of frames on the media thread.
    static constexpr size_t FIFO_FRAMES = 1024;
    /// A stream whose last block's presentation time is this far behind the media clock no longer
    /// arrives: its underruns are not slips.
    static constexpr int64_t RECEIVING_NS = 10'000'000;

    struct Config
    {
        /// Frames left waiting after a tick beyond which the oldest are dropped (an overrun): two
        /// packets at 96 kHz by default.
        size_t max_fill_frames{24};
    };

    BridgeLane()
        : BridgeLane(Config{})
    {}

    explicit BridgeLane(Config const& config)
        : max_fill_frames_{std::min(config.max_fill_frames, FIFO_FRAMES)}
    {}

    /// Channel @p ch of one received packet, its samples presented from @p pts_ns on. Channel 0
    /// begins a packet and queues the last one. RX thread.
    void on_channel(uint8_t const ch, std::span<float const> const samples, int64_t const pts_ns) noexcept
    {
        if (ch == 0) {
            begin_block(samples.size(), pts_ns);
        }
        if (!pending_active_ || ch >= CHANNELS) {
            return;
        }
        size_t const frames = std::min<size_t>(samples.size(), pending_.frames);
        for (size_t i = 0; i < frames; ++i) {
            pending_.samples[(i * CHANNELS) + ch] = samples[i];
        }
    }

    /// The frames of one tick at gPTP time @p now_ns into @p out (interleaved, CHANNELS lanes, at
    /// least @p frames of them): the blocks due by now taken in, then the oldest frames waiting,
    /// silence for what is missing. Media thread.
    void pull(std::span<float> const out, size_t const frames, uint64_t const now_ns) noexcept
    {
        take_due_blocks(now_ns);
        size_t const got = pop_frames(out, frames);
        playing_ = playing_ || got > 0;
        if (got < frames) {
            std::fill(
                out.begin() + static_cast<std::ptrdiff_t>(got * CHANNELS),
                out.begin() + static_cast<std::ptrdiff_t>(frames * CHANNELS),
                0.0F);
            count_underrun(frames - got, now_ns);
        }
        trim_to(max_fill_frames_);
    }

    /// Ticks that found fewer frames than they needed while a stream arrived. Any thread.
    [[nodiscard]] auto underruns() const noexcept -> uint64_t { return underruns_.load(std::memory_order_relaxed); }
    /// The silent frames those ticks were filled with. Any thread.
    [[nodiscard]] auto underrun_frames() const noexcept -> uint64_t { return underrun_frames_.load(std::memory_order_relaxed); }
    /// Ticks after which more than max_fill_frames waited, and the frames dropped. Any thread.
    [[nodiscard]] auto overruns() const noexcept -> uint64_t { return overruns_.load(std::memory_order_relaxed); }
    [[nodiscard]] auto overrun_frames() const noexcept -> uint64_t { return overrun_frames_.load(std::memory_order_relaxed); }
    /// Blocks the pipe had no room for. Any thread.
    [[nodiscard]] auto blocks_dropped() const noexcept -> uint64_t { return blocks_dropped_.load(std::memory_order_relaxed); }
    /// Frames waiting in the FIFO. Media thread.
    [[nodiscard]] auto fill_frames() const noexcept -> size_t { return count_; }

  private:
    /// One received packet's samples, interleaved; its presentation time is the pipe's activation time.
    struct Block
    {
        std::array<float, MAX_BLOCK_FRAMES * CHANNELS> samples{};
        uint32_t frames{0};
    };

    /// The packet just ended queued, and a silent one of @p frames begun at @p pts_ns.
    void begin_block(size_t const frames, int64_t const pts_ns) noexcept
    {
        publish_pending();
        pending_ = Block{};
        pending_.frames = static_cast<uint32_t>(std::min(frames, MAX_BLOCK_FRAMES));
        pending_pts_ns_ = pts_ns;
        pending_active_ = true;
    }

    void publish_pending() noexcept
    {
        if (!pending_active_) {
            return;
        }
        pending_active_ = false;
        if (!pipe_.try_publish(static_cast<uint64_t>(pending_pts_ns_), pending_)) {
            blocks_dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        last_block_pts_ns_.store(pending_pts_ns_, std::memory_order_relaxed);
    }

    void take_due_blocks(uint64_t const now_ns) noexcept
    {
        while (auto const block = pipe_.try_consume_due(now_ns)) {
            push_frames(*block);
        }
    }

    /// A block's frames onto the FIFO, the oldest dropped first when it is full.
    void push_frames(Block const& block) noexcept
    {
        if (count_ + block.frames > FIFO_FRAMES) {
            drop_oldest(count_ + block.frames - FIFO_FRAMES);
        }
        for (size_t i = 0; i < block.frames; ++i) {
            size_t const at = ((head_ + count_ + i) % FIFO_FRAMES) * CHANNELS;
            std::copy_n(
                block.samples.begin() + static_cast<std::ptrdiff_t>(i * CHANNELS),
                CHANNELS,
                fifo_.begin() + static_cast<std::ptrdiff_t>(at));
        }
        count_ += block.frames;
    }

    /// Up to @p frames of the oldest frames into @p out; how many there were.
    [[nodiscard]] auto pop_frames(std::span<float> const out, size_t const frames) noexcept -> size_t
    {
        size_t const got = std::min(frames, count_);
        for (size_t i = 0; i < got; ++i) {
            size_t const at = ((head_ + i) % FIFO_FRAMES) * CHANNELS;
            std::copy_n(
                fifo_.begin() + static_cast<std::ptrdiff_t>(at), CHANNELS, out.begin() + static_cast<std::ptrdiff_t>(i * CHANNELS));
        }
        drop_oldest(got);
        return got;
    }

    void drop_oldest(size_t const frames) noexcept
    {
        size_t const dropped = std::min(frames, count_);
        head_ = (head_ + dropped) % FIFO_FRAMES;
        count_ -= dropped;
    }

    void trim_to(size_t const limit) noexcept
    {
        if (count_ <= limit) {
            return;
        }
        overruns_.fetch_add(1, std::memory_order_relaxed);
        overrun_frames_.fetch_add(count_ - limit, std::memory_order_relaxed);
        drop_oldest(count_ - limit);
    }

    /// @p missing frames a tick at @p now_ns lacked: a slip while a stream that has begun to play
    /// out still arrives, nothing otherwise. A stream that stopped arriving begins again from its
    /// first frames.
    void count_underrun(size_t const missing, uint64_t const now_ns) noexcept
    {
        int64_t const last = last_block_pts_ns_.load(std::memory_order_relaxed);
        if (last == 0 || static_cast<int64_t>(now_ns) - last > RECEIVING_NS) {
            playing_ = false;
            return;
        }
        if (!playing_) {
            return;
        }
        underruns_.fetch_add(1, std::memory_order_relaxed);
        underrun_frames_.fetch_add(missing, std::memory_order_relaxed);
    }

    size_t max_fill_frames_;

    /// RX thread: the packet being gathered.
    Block pending_{};
    int64_t pending_pts_ns_{0};
    bool pending_active_{false};

    itc::MessagePipe<Block, PIPE_CAPACITY, itc::Policy::Timestamped> pipe_{};

    /// Media thread: the FIFO of frames, interleaved.
    std::array<float, FIFO_FRAMES * CHANNELS> fifo_{};
    size_t head_{0};
    size_t count_{0};
    /// Whether frames of the stream arriving have been handed out (its startup is over).
    bool playing_{false};

    std::atomic<int64_t> last_block_pts_ns_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> underrun_frames_{0};
    std::atomic<uint64_t> overruns_{0};
    std::atomic<uint64_t> overrun_frames_{0};
    std::atomic<uint64_t> blocks_dropped_{0};
};

}  // namespace statusbar::avb_entity
