// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_tones.hpp"

#include "statusbar/logging/logging.hpp"
#include "statusbar/status/catch_or_status.hpp"

#include <algorithm>
#include <cmath>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

namespace {

/// Every sample of @p audio clamped to full scale. How many were past it.
auto clamp_to_full_scale(std::span<float> const audio) noexcept -> itc::Count
{
    itc::Count clipped = 0;
    for (float& sample : audio) {
        clipped += std::abs(sample) > 1.0F ? 1U : 0U;
        sample = std::clamp(sample, -1.0F, 1.0F);
    }
    return clipped;
}

}  // namespace

auto AvbEntityTones::create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* const memory_resource)
    -> StatusValue<nanoavb::ModelPtr<AvbEntityTones>>
{
    auto const storage = checked_audio_storage(config);
    if (!storage) {
        return failure(storage.error());
    }
    auto* const resource = memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource();
    auto plan = plan_audio_io(config, *storage, resource);
    if (!plan) {
        return failure(plan.error());
    }
    return success(nanoavb::make_model_ptr<AvbEntityTones>(resource, CreateKey{}, std::move(config), std::move(*plan), resource));
}

AvbEntityTones::AvbEntityTones(
    CreateKey, AvbEntityAudioIOConfig config, AudioIoPlan plan, std::pmr::memory_resource* const memory_resource)
    : config_{std::move(config)}
    , mem_resource_{memory_resource}
    , sample_rate_hz_{plan.sample_rate_hz}
    , samples_per_packet_{plan.sample_rate_hz / ClassA96k::CLASS_A_PACKETS_PER_SEC}
    , tones_{plan.channels, sample_rate_hz_, samples_per_packet_ + 1, mem_resource_}  // +1: a packet the media clock lengthens
    , media_clock_{media_clock_config()}
    , input_mix_{plan.listener_specs, plan.channels, sample_rate_hz_, InputMix::Config{.delay_ns = config_.input_mix_delay_ns}, mem_resource_}
    , handler_{std::move(plan.handler)}
    , kit_{AvbEntityKit::Params{
          .config = config_,
          .handler = handler_,
          .talker_specs = plan.talker_specs,
          .listener_specs = plan.listener_specs,
          .sample_rate = sample_rate_hz_,
          .initial_clock_source = plan.initial_clock_source,
          .crf_clock_source_index = plan.crf_clock_source,
          .media_clock = media_clock_,
          .audio_sink = nullptr,  // the inputs' audio goes nowhere
          .memory_resource = mem_resource_,
      }}
{
    tones_.start(kit_, ToneSet::Defaults{.frequency_hz = config_.tone_freq_hz, .amplitude = config_.tone_amplitude});
    connect_input_mix();
}

void AvbEntityTones::connect_input_mix()
{
    auto* const listener = kit_.listener();
    for (size_t i = 0; (listener != nullptr) && (i < input_mix_.inputs()); ++i) {
        listener->set_consume(
            input_mix_.stream_index(i),
            [this, i](uint8_t const ch, std::span<float const> const s, uint64_t const pts_ns, uint64_t) {
                input_mix_.on_channel(i, ch, s, static_cast<int64_t>(pts_ns));
            });
    }
}

AvbEntityTones::~AvbEntityTones()
{
    // Destructors must not throw; catch_or_status contains any exception from stop() (and compiles to a
    // plain call under -fno-exceptions).
    (void)statusbar::catch_or_status(
        [&]() -> statusbar::Status {
            if (is_running()) {
                // Nobody tells a destructor the time: the latest the control plane was told serves.
                (void)stop(kit_.host().last_told());  // running (the line above): not running is all stop() refuses
            }
            return {};
        },
        std::errc::io_error);
}

auto AvbEntityTones::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // The media clock owns the presentation offset and gives the avtp_timestamp; the stream outputs add
    // none. Set before the kit opens the talker streams, which read it.
    media_clock_ = ptpclient::MediaClockGenerator{media_clock_config()};
    return kit_.start(reactor, now);
}

auto AvbEntityTones::media_clock_config() const -> ptpclient::MediaClockGenerator::Config
{
    return ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(sample_rate_hz_),
        .presentation_offset_ns = effective_presentation_offset_ns(config_)};
}

auto AvbEntityTones::stop(TimePoint const now) -> Status
{
    if (!is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    return kit_.stop(now);
}

void AvbEntityTones::process_audio(
    TimePoint const time, realtime::MonotonicRawClock::time_point const raw_now, PacketSend const send)
{
    auto const base_now_ns = static_cast<uint64_t>(time.time_since_epoch().count());
    kit_.talker().drop_late(send == PacketSend::drop_late);
    for (size_t p = 0; p < config_.packets_per_wake; ++p) {
        process_packet(base_now_ns, p, raw_now);
    }
    kit_.talker().drop_late(false);
}

void AvbEntityTones::process_packet(
    uint64_t const base_now_ns, size_t const p, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const tick = advance_media_clock(
        realtime::GptpClock0::from_ns(static_cast<int64_t>(base_now_ns + (static_cast<uint64_t>(p) * PACKET_INTERVAL_NS))));
    auto const samples = static_cast<size_t>(tick.samples);
    if (samples == 0) {
        return;
    }
    auto const audio = packet_audio(tick.first_index, samples);
    if (on_output_audio_) {
        on_output_audio_(audio, samples);
    }
    transmit(tick, audio, raw_now);
}

void AvbEntityTones::transmit(
    ptpclient::MediaClockGenerator::Emit const& tick,
    std::span<float const> const audio,
    realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const samples = static_cast<size_t>(tick.samples);
    for (auto& slot : kit_.talker().slots_) {
        kit_.talker().transmit_if_due(slot, tick, kit_.talker_should_transmit(slot.spec.index, raw_now), samples, audio);
    }
    // The media thread logs nothing: what the port did not send goes with the next flush.
    (void)kit_.talker().flush_tx();
}

auto AvbEntityTones::set_on_output_audio(OutputAudioFn fn) noexcept -> Status
{
    if (is_running()) {
        return failure(std::make_error_code(std::errc::device_or_resource_busy));
    }
    on_output_audio_ = std::move(fn);
    return success();
}

auto AvbEntityTones::set_local_input(LocalInputFn fn) noexcept -> Status
{
    if (is_running()) {
        return failure(std::make_error_code(std::errc::device_or_resource_busy));
    }
    local_input_ = std::move(fn);
    return success();
}

auto AvbEntityTones::packet_audio(uint64_t const first_index, size_t const samples) -> std::span<float const>
{
    auto audio = tones_.generate(samples);
    if (local_input_) {
        audio = add_local_input(samples);
    }
    return input_mix_.mix(media_clock_, first_index, audio, samples);
}

auto AvbEntityTones::add_local_input(size_t const frames) -> std::span<float const>
{
    auto const audio = std::span<float>{tones_.buffer()}.first(frames * tones_.channels());
    local_input_(audio, frames);
    if (auto const clipped = clamp_to_full_scale(audio); clipped != 0) {
        local_input_clips_.fetch_add(clipped, std::memory_order_relaxed);
    }
    return audio;
}

auto AvbEntityTones::next_packet_due() const -> std::optional<TimePoint>
{
    if (!media_clock_.anchored()) {
        return std::nullopt;
    }
    return TimePoint{media_clock_.due(static_cast<uint32_t>(samples_per_packet_)).time_since_epoch()};
}

auto AvbEntityTones::advance_media_clock(realtime::GptpClock0::time_point const wake) -> ptpclient::MediaClockGenerator::Emit
{
    // The RX path reads the media time as gPTP now (its LATE and EARLY timestamps).
    kit_.tell_gptp_wake(wake);
    // gPTP time, or the rate a CRF input recovers when a controller has selected it (AvbEntityKit::media_rate).
    return media_clock_.advance(
        wake, kit_.media_rate(ptpclient::MediaClockGenerator::Rate{}), static_cast<uint32_t>(samples_per_packet_));
}

void AvbEntityTones::print_state() const
{
    auto log = logging::console();
    log.status(
        "State: supervisor={} gptp={} mvrp[vlan={} declared={} registered={}] channels={}",
        logging::static_str(state_string()),
        logging::static_str(kit_.host().gptp_locked() ? "Locked" : "Unlocked"),
        kit_.current_vlan_id(),
        logging::static_str(kit_.host().mvrp_declares(kit_.current_vlan_id()) ? "yes" : "no"),
        logging::static_str(kit_.host().mvrp_peer_declares(kit_.current_vlan_id()) ? "yes" : "no"),
        tones_.channels());
    log_port_refusals(log, PORT_REFUSALS_IN_STATE, kit_.port_refusals());
    if (auto const* listener = kit_.listener(); listener != nullptr) {
        listener->print_timing();
    }
}

void AvbEntityTones::map_memory(nanoavb::MemoryMap& map) const
{
    auto const at =
        map.block("", "tones entity", sizeof(*this), nanoavb::MemoryKind::fixed, "the entity object, from its resource");
    map_configuration(map, at, config_);
    tones_.map_memory(map, map.member(at, "tone set", sizeof(tones_), nanoavb::MemoryKind::fixed));
    input_mix_.map_memory(map, map.member(at, "input mix", sizeof(input_mix_), nanoavb::MemoryKind::fixed));
    handler_.map_memory(map, map.member(at, "descriptor handler", sizeof(handler_), nanoavb::MemoryKind::fixed));
    kit_.map_memory(map, map.member(at, "kit", sizeof(kit_), nanoavb::MemoryKind::fixed));
}

}  // namespace statusbar::avb_entity
