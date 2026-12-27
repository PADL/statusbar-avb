#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/realtime/realtime_clock.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace statusbar::udptun {

/// Bounded ring buffer of (timestamp_ns, payload) entries with backward
/// timestamp-keyed lookup. Caller is expected to feed monotonically
/// non-decreasing timestamps; entries are stored in record order and the
/// `at_or_before` lookup walks backward from the newest entry.
///
/// Used by the udptun TX path for two purposes:
///   - RedundantTxBuffer: keep recent primary sends so the redundant
///     stream can replay each primary `temporal_shift` ms later.
///   - TxHistory: keep recent (timestamp, sent_count) so the report path
///     can apply a "missing" grace window before declaring loss.
///
/// Lookup is O(N) backward-scan; in practice the answer is one of the
/// most recent entries (target = now - small_offset), so the loop exits
/// quickly. The ring itself is fixed-size so there are no allocations
/// after construction.
template <typename Payload, size_t N>
class MonotonicRing
{
  public:
    static constexpr size_t capacity = N;

    /// The clock the entries are recorded against: the tunnel's own
    /// CLOCK_MONOTONIC_RAW. The forms that take a count came first and
    /// mean the same instants.
    using time_point = realtime::MonotonicRawClock::time_point;

    struct Entry
    {
        int64_t timestamp_ns{0};
        Payload payload{};

        /// When the entry was recorded.
        [[nodiscard]] constexpr auto time() const noexcept -> time_point
        {
            return realtime::MonotonicRawClock::from_ns(timestamp_ns);
        }
    };

    /// Record @p payload at @p at. The caller feeds times that do not go back.
    void record(time_point const at, Payload const& payload) noexcept { record(realtime::MonotonicRawClock::to_ns(at), payload); }

    /// The entry recorded last at or before @p target, or nothing when the
    /// ring is empty or everything it still holds is later.
    [[nodiscard]] auto entry_at_or_before(time_point const target) const noexcept -> std::optional<Entry>
    {
        return entry_at_or_before(realtime::MonotonicRawClock::to_ns(target));
    }

    void record(int64_t timestamp_ns, Payload const& payload) noexcept
    {
        // The backward scan in entry_at_or_before() relies on entries
        // stored in non-decreasing timestamp order. A timestamp before
        // the last one recorded is not stored: it is counted.
        if ((size_ != 0) && (timestamp_ns < last_recorded_ts_ns_)) {
            ++refused_backward_;
            return;
        }
        entries_[next_write_] = Entry{.timestamp_ns = timestamp_ns, .payload = payload};
        last_recorded_ts_ns_ = timestamp_ns;
        next_write_ = (next_write_ + 1) % capacity;
        if (size_ < capacity) {
            ++size_;
        }
    }

    /// Return the entry whose timestamp is the largest <= target_ns, or
    /// nullopt if the ring is empty or the target predates every retained
    /// entry (the desired record has aged out).
    [[nodiscard]] auto entry_at_or_before(int64_t target_ns) const noexcept -> std::optional<Entry>
    {
        if (size_ == 0) {
            return std::nullopt;
        }
        for (size_t i = 0; i < size_; ++i) {
            size_t const idx = (next_write_ + capacity - 1 - i) % capacity;
            if (entries_[idx].timestamp_ns <= target_ns) {
                return entries_[idx];
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }
    [[nodiscard]] auto size() const noexcept -> size_t { return size_; }

    /// How many records were offered with a timestamp before the last one
    /// recorded, and not stored.
    [[nodiscard]] auto refused_backward() const noexcept -> uint64_t { return refused_backward_; }

  private:
    std::array<Entry, capacity> entries_{};
    size_t next_write_{0};
    size_t size_{0};
    int64_t last_recorded_ts_ns_{0};
    uint64_t refused_backward_{0};
};

}  // namespace statusbar::udptun
