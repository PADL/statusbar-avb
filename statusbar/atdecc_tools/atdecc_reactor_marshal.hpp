#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ReactorMarshal — cross-thread task delivery into the reactor loop.
///
/// A ControllerService backend whose native event delivery happens on a
/// foreign thread (e.g. a platform framework's dispatch queue) posts
/// tasks here from that thread; the reactor polls the marshal's fd and
/// runs every posted task on the reactor thread in on_ready(). This is
/// what keeps the ControllerService contract's "all sink callbacks and
/// completions are delivered single-threaded" promise on such backends.
///
/// Implementation: a net::NotificationPipe plus a mutex-guarded task queue. post()
/// is safe from any thread; on_ready() must only run on the reactor
/// thread (the Pollable contract already guarantees that).

#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_notify.hpp"
#include "statusbar/net/net_timed_pollable.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace statusbar::atdecc_tools {

class ReactorMarshal final : public net::TimedPollable
{
  public:
    /// Task capacity is sized so a marshaled AEM command outcome — the
    /// completion closure plus an owned copy of a full 512-byte response
    /// payload — fits without heap allocation.
    static constexpr size_t TASK_CAPACITY = 768;
    using Task = statusbar::sg14::inplace_function<void(), TASK_CAPACITY>;

    ReactorMarshal() = default;
    ~ReactorMarshal() override = default;

    ReactorMarshal(ReactorMarshal const&) = delete;
    auto operator=(ReactorMarshal const&) -> ReactorMarshal& = delete;
    ReactorMarshal(ReactorMarshal&&) = delete;
    auto operator=(ReactorMarshal&&) -> ReactorMarshal& = delete;

    /// True when the wakeup pipe opened successfully.
    [[nodiscard]] auto valid() const noexcept -> bool { return pipe_.valid(); }

    /// Success for a valid marshal, otherwise why its wakeup pipe did not open.
    [[nodiscard]] auto open_status() const noexcept -> Status { return pipe_.open_status(); }

    /// Queue @p task for execution on the reactor thread. Safe from any
    /// thread. A full pipe is harmless (the queue still grows; any byte
    /// already in the pipe wakes the reactor, which drains the whole queue).
    void post(Task task)
    {
        {
            std::lock_guard<std::mutex> const lock{mutex_};
            queue_.push_back(std::move(task));
        }
        (void)pipe_.notify(WAKE);  // false is a full pipe, or one that never opened (valid())
    }

    /// Number of tasks waiting (diagnostic; racy by nature).
    [[nodiscard]] auto pending() const -> size_t
    {
        std::lock_guard<std::mutex> const lock{mutex_};
        return queue_.size();
    }

    // ---- Pollable (reactor thread) ----------------------------------------

    [[nodiscard]] auto fd() const noexcept -> int override { return pipe_.read_fd(); }

    void on_ready_at(net::ReactorClock::time_point /*now*/) override
    {
        // Drain the wakeup bytes, then run every queued task, in order.
        pipe_.drain([](uint8_t /*wake*/) {});
        std::vector<Task> tasks;
        {
            std::lock_guard<std::mutex> const lock{mutex_};
            tasks.swap(queue_);
        }
        for (auto& task : tasks) {
            task();
        }
    }

    void tick_at(net::ReactorClock::time_point /*now*/) override {}

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

  private:
    static constexpr uint8_t WAKE = 1;

    net::NotificationPipe pipe_{net::NotificationPipe::create()};
    mutable std::mutex mutex_;
    std::vector<Task> queue_;
};

}  // namespace statusbar::atdecc_tools
