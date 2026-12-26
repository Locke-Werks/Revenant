// BurstFeed: detections, receivers, transcripts and decoded messages turned
// into bursts and what is pinned to them.
//
// The wrong implementations these reject: a held track observed again on every
// poll, a burst stamped with a sample index instead of a time, a payload field
// shown as who was talking, and a message from a closed receiver pinned to 0 Hz.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include "models/burst_feed.h"

using namespace revenant;
using revenant::ui::BurstFeed;
using revenant::ui::kBurstSecondNs;

namespace {

constexpr std::int64_t kT0 = 1'760'000'000LL * kBurstSecondNs;
constexpr std::uint64_t kRate = 1'000'000;

rpc::Detection track(std::uint64_t id, std::int64_t hz, std::uint64_t first, std::uint64_t last)
{
    rpc::Detection d;
    d.id = id;
    d.center_hz = hz;
    d.bandwidth_hz = 12'500;
    d.first_seen = first;
    d.last_seen = last;
    d.last_detected = last;
    return d;
}

}  // namespace

TEST_CASE("a detection's samples become wall clock against the anchor", "[burst]")
{
    BurstFeed feed;
    feed.anchor(10 * kRate, static_cast<double>(kRate), kT0);
    auto d = track(1, 100'000'000, 8 * kRate, 9 * kRate);
    d.label.name = "never shown";
    feed.detections({d});
    REQUIRE(feed.timeline().bursts().size() == 1);
    const auto& b = feed.timeline().bursts().front();
    CHECK(b.start_ns == kT0 - 2 * kBurstSecondNs);
    CHECK(b.end_ns == kT0 - kBurstSecondNs);
    CHECK(b.mode.empty());
}

TEST_CASE("a track detected no further opens nothing after its burst closed", "[burst]")
{
    BurstFeed feed;
    const auto held = track(1, 100'000'000, 8 * kRate, 9 * kRate);
    feed.anchor(10 * kRate, static_cast<double>(kRate), kT0);
    feed.detections({held});
    feed.tick(kT0 + 5 * kBurstSecondNs);
    feed.anchor(15 * kRate, static_cast<double>(kRate), kT0 + 5 * kBurstSecondNs);
    feed.detections({held});
    REQUIRE(feed.timeline().bursts().size() == 1);
    CHECK_FALSE(feed.timeline().bursts().front().open);
}

TEST_CASE("a new detector's tracks count from the start again", "[burst]")
{
    BurstFeed feed;
    feed.anchor(10 * kRate, static_cast<double>(kRate), kT0);
    feed.detections({track(1, 100'000'000, 8 * kRate, 9 * kRate)});
    feed.close_open();
    feed.forget_tracks();
    feed.anchor(kRate, static_cast<double>(kRate), kT0 + kBurstSecondNs);
    feed.detections({track(1, 146'000'000, kRate / 2, kRate)});
    REQUIRE(feed.timeline().bursts().size() == 2);
    CHECK(feed.timeline().bursts().front().center_hz == 100'000'000);
    CHECK_FALSE(feed.timeline().bursts().front().open);
    CHECK(feed.timeline().bursts().back().center_hz == 146'000'000);
    CHECK(feed.timeline().bursts().back().open);
}

TEST_CASE("without a rate detections say nothing", "[burst]")
{
    BurstFeed feed;
    feed.anchor(10 * kRate, 0.0, kT0);
    feed.detections({track(1, 100'000'000, 8 * kRate, 9 * kRate)});
    CHECK(feed.timeline().bursts().empty());
}

TEST_CASE("a burst's identifiers are who and on what, and never the payload", "[burst]")
{
    const std::vector<rpc::DecodedField> fields{{"talkgroup", std::int64_t{1201}},
                                                {"nac", std::int64_t{0x293}},
                                                {"payload", std::string("secret")}};
    CHECK(ui::burst_ids_of(fields) ==
          std::vector<std::string>{"talkgroup=1201", "nac=0x293 (659)"});
}

TEST_CASE("a message whose receiver has gone is placed where a transcript had it", "[burst]")
{
    BurstFeed feed;
    feed.receiver({.key = 5, .hz = 100'000'000, .bandwidth_hz = 12'500, .mode = "dmr"},
                  kT0 - kBurstSecondNs, kT0);
    rpc::DecodedMessage m;
    m.vrx = 5;
    m.decoder = "dmr";
    m.kind = "header";
    feed.decoded(m, 0, kT0, kT0);
    CHECK(feed.timeline().bursts().front().attachments.empty());
    CHECK(feed.timeline().pending() == 0);

    rpc::Transcript t;
    t.vrx = 5;
    t.center_hz = 100'000'000;
    t.latency_ms = 500.0;
    t.text = "copy";
    feed.transcript(t, kT0);
    feed.decoded(m, 0, kT0, kT0);
    const auto& b = feed.timeline().bursts().front();
    CHECK(b.transcript() == "copy");
    CHECK(b.decoded() == "dmr header");
}
