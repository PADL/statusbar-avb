// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file gptp_ntpshm.cpp
/// @brief Implementation of NTP shared memory reader for PTP time access.

#include "statusbar/gptp/gptp_ntpshm.hpp"

#if defined(__linux__)

namespace statusbar::gptp {

auto NtpShmErrorCategory::message(int ev) const -> std::string
{
    switch (static_cast<NtpShmError>(ev)) {
        case NtpShmError::attach_failed:
            return "Failed to attach to NTP SHM segment";
        case NtpShmError::no_valid_sample:
            return "No valid sample available in NTP SHM";
        default:
            return "Unknown NTP SHM error";
    }
}

auto NtpShmReader::open(int segment) noexcept -> StatusValue<NtpShmReader>
{
    if (!is_ntpshm_segment(segment)) {
        return std::unexpected(make_error_code(NtpShmError::attach_failed));
    }
    // Obtain the SysV shared memory ID for the NTP SHM segment.
    // Key is NTPSHM_KEY_BASE + segment index (e.g. 0x4E545030 for NTP0).
    int const shmid = ::shmget(NTPSHM_KEY_BASE + segment, sizeof(NtpShmSegment), 0600);
    if (shmid == -1) {
        return std::unexpected(make_error_code(NtpShmError::attach_failed));
    }
    // Attach the segment read-only into our address space.
    void* addr = ::shmat(shmid, nullptr, SHM_RDONLY);
    // NOLINTNEXTLINE(performance-no-int-to-ptr, cppcoreguidelines-pro-type-reinterpret-cast)
    if (addr == reinterpret_cast<void*>(-1)) {  // canonical MAP_FAILED sentinel
        return std::unexpected(make_error_code(NtpShmError::attach_failed));
    }
    return NtpShmReader(static_cast<NtpShmSegment const*>(addr));
}

auto NtpShmReader::operator=(NtpShmReader&& other) noexcept -> NtpShmReader&
{
    if (this != &other) {
        if (shm_ != nullptr) {
            ::shmdt(shm_);
        }
        shm_ = other.shm_;
        other.shm_ = nullptr;
    }
    return *this;
}

namespace {

/// The two timestamps of @p shm as they stand, in nanoseconds. The caller
/// reads the segment's count before and after to know that they belong to
/// one sample. The segment is written by another process: a timestamp that
/// is no time (is_kernel_time()) is no sample.
[[nodiscard]] auto timestamps_of(NtpShmSegment const& shm) noexcept -> StatusValue<NtpShmSample>
{
    auto const ptp_ns = kernel_time_ns(shm.clock_timestamp_sec, shm.clock_timestamp_nsec);
    auto const local_ns = kernel_time_ns(shm.receive_timestamp_sec, shm.receive_timestamp_nsec);
    if ((!ptp_ns.has_value()) || (!local_ns.has_value())) {
        return std::unexpected(make_error_code(NtpShmError::no_valid_sample));
    }
    return success(NtpShmSample{.ptp_ns = *ptp_ns, .local_ns = *local_ns});
}

/// The PTP time when CLOCK_REALTIME reads @p now, through @p sample; no
/// sample when the reading is no time or the PTP time cannot be formed.
[[nodiscard]] auto ptp_time_at(NtpShmSample const& sample, timespec const& now) noexcept -> StatusValue<int64_t>
{
    auto const now_ns = kernel_time_ns(now.tv_sec, now.tv_nsec);
    auto const ptp_ns = now_ns.has_value() ? time_through_pair_ns(sample.ptp_ns, sample.local_ns, *now_ns) : std::nullopt;
    if (!ptp_ns.has_value()) {
        return std::unexpected(make_error_code(NtpShmError::no_valid_sample));
    }
    return success(*ptp_ns);
}

}  // namespace

auto NtpShmReader::read_sample() const noexcept -> StatusValue<NtpShmSample>
{
    for (int attempt = 0; attempt < 10; ++attempt) {
        int const c1 = shm_->count;
        if ((shm_->valid == 0) || ((c1 & 1) != 0)) {
            continue;
        }

        auto const sample = timestamps_of(*shm_);

        int const c2 = shm_->count;
        if ((c2 == c1) && (shm_->valid != 0)) {
            return sample;
        }
    }
    return std::unexpected(make_error_code(NtpShmError::no_valid_sample));
}

auto NtpShmReader::get_ptp_time_ns() const noexcept -> StatusValue<int64_t>
{
    auto sample_result = read_sample();
    if (!sample_result) {
        return forward_failure(sample_result);
    }

    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    return ptp_time_at(*sample_result, now);
}

}  // namespace statusbar::gptp

#endif  // __linux__
