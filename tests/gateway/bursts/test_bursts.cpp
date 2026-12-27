#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tools/gateway/parts/bursts/part.h"

using namespace revenant;
using namespace revenant::gateway;

namespace {

constexpr std::uint64_t kRate = 2'400'000;
constexpr std::uint64_t kStart = 100 * kRate;
constexpr std::int64_t kSecond = 1'000'000'000;

// A part, a clock the test moves, and a client that applies what it is sent as
// the protocol page says to.
struct Band {
    std::int64_t now_ns = fixtures::kNoonNs;
    std::unique_ptr<Part> part;
    std::unique_ptr<test::FakeBench> bench;
    std::map<std::string, std::string> client;  // rows by id
    std::size_t read = 0;

    explicit Band(std::size_t most = 500)
        : part(make_bursts({.now_ns = [this] { return now_ns; }, .most = most})),
          bench(std::make_unique<test::FakeBench>(*part))
    {
        part->started(*bench);
        receive();
    }
    Band(const Band&) = delete;
    Band& operator=(const Band&) = delete;

    [[nodiscard]] double seconds() const
    {
        return static_cast<double>(now_ns - fixtures::kNoonNs) / 1e9;
    }
    [[nodiscard]] std::uint64_t sample() const
    {
        return kStart + static_cast<std::uint64_t>(seconds() * static_cast<double>(kRate));
    }

    [[nodiscard]] rpc::Detection signal(std::uint64_t id, std::int64_t hz) const
    {
        rpc::Detection d;
        d.id = id;
        d.center_hz = hz;
        d.bandwidth_hz = 12'500;
        d.snr_2500_db = 20.0;
        d.state = rpc::TrackState::Live;
        d.first_seen = sample();
        d.last_seen = sample();
        d.last_detected = sample();
        return d;
    }

    void hear(std::vector<rpc::Detection> list)
    {
        rpc::DetectionList all;
        all.detections = std::move(list);
        all.last_decision = sample();
        part->detections(*bench, all, sample());
        tick();
    }
    void tick()
    {
        part->tick(*bench, Part::Clock::time_point(std::chrono::nanoseconds(now_ns)));
        receive();
    }
    void pass(std::int64_t ms)
    {
        for (std::int64_t t = 0; t < ms; t += 100) {
            now_ns += 100'000'000;
            tick();
        }
    }

    void receive()
    {
        for (; read < bench->told.size(); ++read) {
            const auto& told = bench->told[read];
            REQUIRE(told.key == "bursts");
            apply(told.change.value_or(told.whole));
            // Every change leaves the client with what a new one is sent.
            const auto same = std::exchange(client, {});
            apply(told.whole);
            REQUIRE(ids() == ids_of(same));
        }
    }
    void apply(const std::string& json)
    {
        const auto event = as_args(json);
        REQUIRE(event);
        if (*event->get_bool("whole")) {
            client.clear();
        }
        const auto items = objects_arg(*event, "items");
        REQUIRE(items);
        for (const auto& item : *items) {
            client[*item.get_string("id")] = json;
            last[*item.get_string("id")] = item;
        }
        if (event->has("removed")) {
            const auto gone = texts_arg(*event, "removed");
            REQUIRE(gone);
            for (const std::string& id : *gone) {
                CHECK(client.erase(id) == 1);
            }
        }
        REQUIRE(*event->get_u64("total") == client.size());
    }
    std::map<std::string, webgate::Command> last;

    [[nodiscard]] static std::vector<std::string> ids_of(
        const std::map<std::string, std::string>& rows)
    {
        std::vector<std::string> out;
        for (const auto& [id, row] : rows) {
            out.push_back(id);
        }
        return out;
    }
    [[nodiscard]] std::vector<std::string> ids() const { return ids_of(client); }
    [[nodiscard]] std::size_t events() const { return bench->told.size(); }
    [[nodiscard]] const webgate::Command& row(const std::string& id) { return last.at(id); }
};

[[nodiscard]] rpc::DecodedMessage message(std::string text)
{
    rpc::DecodedMessage m;
    m.decoder = "p25p1";
    m.kind = "ldu1";
    m.text = std::move(text);
    m.fields = {{"talkgroup", std::int64_t{1201}}, {"algorithm_id", std::int64_t{128}}};
    return m;
}

}  // namespace

TEST_CASE("The published bursts examples are accepted or refused as they say", "[gateway][bursts]")
{
    fixtures::Cases cases;
    fixtures::add_bursts(cases);
    fixtures::check_cases(cases, bursts_operations());
}

TEST_CASE("A transmission is told at its start and at its end", "[gateway][bursts]")
{
    Band band;
    CHECK(band.part->wants_detections());
    REQUIRE(band.events() == 1);
    CHECK(band.client.empty());

    auto d = band.signal(7, 100'250'000);
    d.label.kind = rpc::LabelKind::AnalogModulation;
    d.label.name = "nfm";
    d.first_seen -= kRate / 2;
    band.hear({d});
    REQUIRE(band.client.size() == 1);
    CHECK(*band.row("1").get_bool("onAir"));
    CHECK_FALSE(band.row("1").has("endNs"));
    CHECK(*band.row("1").get_string("mode") == "nfm");
    CHECK(*band.row("1").get_i64("hz") == 100'250'000);
    CHECK(*band.row("1").get_i64("bandwidthHz") == 12'500);
    CHECK(*decimal_arg(band.row("1"), "startNs") == fixtures::kNoonNs - kSecond / 2);

    // On the air and no more than that: nothing to say.
    const std::size_t before = band.events();
    for (int i = 0; i < 6; ++i) {
        band.pass(500);
        d.last_detected = band.sample();
        d.snr_2500_db += 1.0;
        d.center_hz += 10;
        band.hear({d});
    }
    CHECK(band.events() == before);

    const std::int64_t end = band.now_ns;
    band.pass(2'000);
    CHECK(band.events() == before);
    band.pass(600);
    REQUIRE(band.events() == before + 1);
    CHECK_FALSE(*band.row("1").get_bool("onAir"));
    CHECK(*decimal_arg(band.row("1"), "endNs") == end);
    CHECK(*band.row("1").get_double("snrDb") == 26.0);
}

TEST_CASE("Text is pinned to the burst it belongs to, an event a second", "[gateway][bursts]")
{
    Band band;
    const std::uint32_t vrx = band.bench->add(100'250'000, rpc::Demod::Nfm);
    band.hear({band.signal(7, 100'250'000), band.signal(8, 100'600'000)});
    band.pass(1'000);
    const std::size_t before = band.events();

    for (int i = 0; i < 9; ++i) {
        band.part->decoded(*band.bench, vrx, message("talkgroup 1201"), band.now_ns);
        band.pass(100);
    }
    CHECK(band.events() <= before + 1);
    band.pass(1'100);
    CHECK(band.events() <= before + 3);
    const auto& row = band.row("1");
    CHECK(row.get_string("text")->starts_with("p25p1: talkgroup 1201"));
    const auto heard = objects_arg(row, "heard");
    REQUIRE(heard);
    REQUIRE(heard->size() == 1);  // said nine times, and the algorithm is nobody
    CHECK(*heard->front().get_string("key") == "talkgroup");
    CHECK(*heard->front().get_string("value") == "1201");
    CHECK_FALSE(band.row("2").has("text"));

    rpc::Transcript t;
    t.vrx = 999;
    t.center_hz = 100'600'000;
    t.source_start = kStart;
    t.source_end = kStart + kRate / 4;
    t.text = "go ahead";
    band.part->transcript(*band.bench, 0, t);  // its receiver has gone
    band.pass(1'500);
    CHECK(*band.row("2").get_string("transcript") == "go ahead");
}

TEST_CASE("A message with no receiver is pinned to nothing", "[gateway][bursts]")
{
    Band band;
    band.hear({band.signal(7, 100'250'000)});
    band.part->decoded(*band.bench, 0, message("wideband"), band.now_ns);
    band.part->decoded(*band.bench, 55, message("gone"), band.now_ns);
    band.pass(1'500);
    CHECK_FALSE(band.row("1").has("text"));
}

TEST_CASE("Long and broken text is cut", "[gateway][bursts]")
{
    Band band;
    const std::uint32_t vrx = band.bench->add(100'250'000, rpc::Demod::Nfm);
    band.hear({band.signal(7, 100'250'000)});
    auto m = message(std::string(50'000, 'a'));
    m.fields.clear();
    for (int i = 0; i < 40; ++i) {
        m.fields.push_back({"callsign", std::string(400, static_cast<char>('A' + i % 26)) +
                                            std::to_string(i)});
    }
    band.part->decoded(*band.bench, vrx, m, band.now_ns);
    band.pass(1'500);
    CHECK(band.row("1").get_string("text")->size() <= 1'000);
    const auto heard = objects_arg(band.row("1"), "heard");
    REQUIRE(heard);
    CHECK(heard->size() == 16);
    CHECK(heard->front().get_string("value")->size() == 100);
}

TEST_CASE("A plugin's receiver is a transmission while it is open, the client's is none",
          "[gateway][bursts]")
{
    Band band;
    band.bench->add(100'100'000, rpc::Demod::Nfm);
    const std::uint32_t call = band.bench->add(100'400'000, rpc::Demod::P25p1);
    band.bench->held.at(call).opened_by = "trunk";
    band.pass(3'000);
    REQUIRE(band.client.size() == 1);
    CHECK(*band.row("1").get_i64("hz") == 100'400'000);
    CHECK(*band.row("1").get_string("mode") == "p25p1");
    CHECK(*band.row("1").get_bool("onAir"));
    band.bench->remove(call, "callEnded");
    band.pass(3'000);
    CHECK_FALSE(*band.row("1").get_bool("onAir"));
}

TEST_CASE("Rows past the bound are the oldest off the air, and are named", "[gateway][bursts]")
{
    Band band(3);
    for (std::uint64_t i = 0; i < 6; ++i) {
        band.hear({band.signal(10 + i, 100'000'000 + 50'000 * static_cast<std::int64_t>(i))});
        band.pass(3'000);
    }
    CHECK(band.ids() == std::vector<std::string>{"4", "5", "6"});
    const auto changes = std::ranges::count_if(band.bench->told, [](const auto& t) {
        return t.change && t.change->find("\"removed\"") != std::string::npos;
    });
    CHECK(changes > 0);
}

TEST_CASE("A station on the air stays listed however many come and go", "[gateway][bursts]")
{
    // Room for the station and the few that have not run out of hang time.
    Band band(6);
    auto station = band.signal(1, 99'500'000);
    band.hear({station});
    for (std::uint64_t i = 0; i < 40; ++i) {
        band.pass(1'000);
        station.last_detected = band.sample();
        band.hear({station, band.signal(10 + i, 100'000'000 + 50'000 * static_cast<std::int64_t>(i))});
    }
    CHECK(band.client.size() == 6);
    CHECK(band.client.contains("1"));
    CHECK(*band.row("1").get_bool("onAir"));
}

TEST_CASE("A long burst is told with its end when 500 younger ones exist", "[gateway][bursts]")
{
    Band band;
    auto station = band.signal(1, 99'500'000);
    bool on_air = true;
    std::uint64_t track = 10;
    // 500 short ones, ten at a time, each over before the next on its frequency.
    const auto five_hundred = [&] {
        for (int round = 0; round < 50; ++round) {
            std::vector<rpc::Detection> list;
            for (std::int64_t i = 0; i < 10; ++i) {
                list.push_back(band.signal(track++, 100'100'000 + 50'000 * i));
            }
            for (int second = 0; second < 3; ++second) {
                if (on_air) {
                    station.last_detected = band.sample();
                    list.push_back(station);
                }
                band.hear(std::exchange(list, {}));
                band.pass(1'000);
            }
        }
    };
    band.hear({station});
    five_hundred();
    REQUIRE(band.client.size() == 500);
    REQUIRE(band.client.contains("1"));
    REQUIRE(*band.row("1").get_bool("onAir"));

    // Its end is the newest though its start is the oldest.
    on_air = false;
    band.pass(3'000);
    REQUIRE(band.client.size() == 500);
    REQUIRE(band.client.contains("1"));
    CHECK_FALSE(*band.row("1").get_bool("onAir"));
    CHECK(band.row("1").has("endNs"));

    // It is let go once 500 others have ended after it, and by `removed`.
    five_hundred();
    band.pass(3'000);
    CHECK(band.client.size() == 500);
    CHECK_FALSE(band.client.contains("1"));
    CHECK_FALSE(*band.row("1").get_bool("onAir"));
}

TEST_CASE("clearBursts is a whole empty list and names nothing removed", "[gateway][bursts]")
{
    Band band;
    band.hear({band.signal(7, 100'250'000)});
    band.pass(3'000);
    REQUIRE(band.client.size() == 1);
    REQUIRE(band.bench->send("clearBursts"));
    const auto& cleared = band.bench->told.back();
    CHECK_FALSE(cleared.change);
    CHECK(cleared.whole == bursts_event({}));
    CHECK(cleared.whole.find("removed") == std::string::npos);
}

TEST_CASE("clearBursts empties the list, and what is on the air comes back", "[gateway][bursts]")
{
    Band band;
    auto d = band.signal(7, 100'250'000);
    band.hear({d});
    const auto done = band.bench->send("clearBursts");
    REQUIRE(done);
    CHECK(done->json == "{}");
    band.receive();
    CHECK(band.client.empty());
    CHECK_FALSE(band.bench->told.back().change);

    band.pass(500);
    d.last_detected = band.sample();
    band.hear({d});
    REQUIRE(band.client.size() == 1);
    CHECK(band.client.contains("2"));
    CHECK(*decimal_arg(band.row("2"), "startNs") == fixtures::kNoonNs);
}

TEST_CASE("Another centre ends what is on the air and keeps the list", "[gateway][bursts]")
{
    Band band;
    band.hear({band.signal(1, 100'250'000)});
    band.bench->source_now.center_hz = 146'000'000;
    band.part->source_changed(*band.bench);
    band.tick();
    REQUIRE(band.client.size() == 1);
    CHECK_FALSE(*band.row("1").get_bool("onAir"));

    // The new detector counts its tracks from 1 again.
    band.pass(200);
    band.hear({band.signal(1, 146'520'000)});
    REQUIRE(band.client.size() == 2);
    CHECK(*band.row("1").get_i64("hz") == 100'250'000);
    CHECK(*band.row("2").get_i64("hz") == 146'520'000);
}

TEST_CASE("The list outlives the engine and not the client", "[gateway][bursts]")
{
    Band band;
    band.hear({band.signal(1, 100'250'000)});
    band.part->stopped();
    band.now_ns += 5 * kSecond;
    band.part->started(*band.bench);
    band.receive();
    REQUIRE(band.client.size() == 1);
    CHECK_FALSE(*band.row("1").get_bool("onAir"));
    CHECK_FALSE(band.bench->told.back().change);

    // A sample count that starts at the beginning again.
    rpc::DetectionList list;
    auto d = band.signal(1, 100'250'000);
    d.first_seen = d.last_seen = d.last_detected = kRate;
    list.detections = {d};
    list.last_decision = kRate;
    band.part->detections(*band.bench, list, 0);  // the source's position is not known
    band.tick();
    REQUIRE(band.client.size() == 2);
    CHECK(*decimal_arg(band.row("2"), "startNs") == band.now_ns);

    band.part->stopped();
    band.part->reset();
    band.part->started(*band.bench);
    band.receive();
    CHECK(band.client.empty());
}

TEST_CASE("With no radio open nothing is heard", "[gateway][bursts]")
{
    Band band;
    band.bench->source_now.rate_hz = 0;
    band.hear({band.signal(1, 100'250'000)});
    band.pass(1'000);
    CHECK(band.client.empty());
    CHECK(band.events() == 1);
}
