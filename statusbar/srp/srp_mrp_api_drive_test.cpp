// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The API drive of srp_mrp_api_drive.hpp run over operation lists from a
// seeded generator, the same lists on every run: every PDU A or B sends
// must be read whole by the other. A failure prints the seed, the input's
// index and the operation after which it failed, which replays it.

#include "statusbar/srp/srp_mrp_api_drive.hpp"

#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <print>
#include <random>
#include <span>
#include <vector>

using namespace statusbar;
using statusbar::srp::api_drive::DriveResult;

namespace {

using DriveFn = DriveResult (*)(std::span<uint8_t const>);

/// What the runs of one seed did, summed.
struct Totals
{
    static constexpr size_t max_failures_shown = 8;

    size_t failures{0};
    size_t steps{0};
    size_t pdus_sent{0};
    size_t pdus_delivered{0};
    size_t refusals{0};
    size_t longest_pdu{0};

    void add(uint64_t const seed, size_t const index, DriveResult const& r)
    {
        steps += r.steps;
        pdus_sent += r.pdus_sent;
        pdus_delivered += r.pdus_delivered;
        refusals += r.refusals;
        longest_pdu = std::max(longest_pdu, r.longest_pdu);
        note_failure(seed, index, r);
    }

    void note_failure(uint64_t const seed, size_t const index, DriveResult const& r)
    {
        if (r.ok()) {
            return;
        }
        if (++failures <= max_failures_shown) {
            std::println("  seed {:#x} input {}: after operation {}: {}", seed, index, r.failed_step, r.failure);
        }
    }
};

/// One input of 1 to 1024 octets.
auto random_input(std::mt19937_64& rng) -> std::vector<uint8_t>
{
    std::vector<uint8_t> bytes(1 + (rng() % 1024));
    for (auto& b : bytes) {
        b = static_cast<uint8_t>(rng());
    }
    return bytes;
}

/// @p count inputs from std::mt19937_64 seeded with @p seed, whose output
/// the standard fixes, through @p drive.
auto run_seeded(DriveFn const drive, uint64_t const seed, size_t const count) -> Totals
{
    std::mt19937_64 rng{seed};
    Totals totals{};
    for (size_t i = 0; i < count; ++i) {
        totals.add(seed, i, drive(random_input(rng)));
    }
    return totals;
}

auto drive_bytes(DriveFn const drive, std::span<uint8_t const> const bytes) -> DriveResult
{
    return drive(bytes);
}

}  // namespace

TEST(srp_mrp_api_drive, msrp_random_operation_lists)
{
    auto const totals = run_seeded(&srp::api_drive::drive_msrp, 0x4d535250, 500);
    EXPECT_EQ(totals.failures, 0U);
    EXPECT_TRUE(totals.pdus_delivered > 2000);  // the lists do exchange PDUs
    EXPECT_TRUE(totals.refusals > 0);           // fill the tables
    EXPECT_TRUE(totals.longest_pdu > 1200);     // and come near a full PDU
}

TEST(srp_mrp_api_drive, mvrp_random_operation_lists)
{
    auto const totals = run_seeded(&srp::api_drive::drive_mvrp, 0x4d565250, 500);
    EXPECT_EQ(totals.failures, 0U);
    EXPECT_TRUE(totals.pdus_delivered > 2000);
    EXPECT_TRUE(totals.refusals > 0);
}

TEST(srp_mrp_api_drive, msrp_leaveall_of_an_empty_table_is_read_whole)
{
    // Small tables; advance 15 s, so the LeaveAll timer of each side expires
    // with nothing declared; deliver A to B, then B to A.
    std::array<uint8_t, 7> const ops{0, 3, 18, 0, 0, 0, 1};
    auto const r = drive_bytes(&srp::api_drive::drive_msrp, ops);
    EXPECT_TRUE(r.ok());
    EXPECT_TRUE(r.pdus_delivered >= 2);
}

TEST(srp_mrp_api_drive, msrp_declarations_cross_the_lan)
{
    // A declares Talker Advertise 1, B a Listener Ready for it and Domain A;
    // 200 ms passes; both deliver; 30 s passes (a LeaveAll each); both deliver.
    std::array<uint8_t, 25> const ops{0, 8, 0, 0, 0, 12, 1, 0, 2, 15, 1, 0, 0, 3, 7, 0, 0, 0, 1, 3, 19, 0, 0, 0, 1};
    auto const r = drive_bytes(&srp::api_drive::drive_msrp, ops);
    EXPECT_TRUE(r.ok());
    EXPECT_TRUE(r.pdus_delivered >= 3);
}

TEST_MAIN(statusbar_srp, srp_mrp_api_drive_test)
