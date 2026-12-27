#include <catch2/catch_test_macros.hpp>

#include <format>
#include <limits>

#include <capnp/message.h>

#include "core/rpc/convert.h"
#include "core/rpc/decoders.h"
#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/gateway/support/hostile.h"
#include "tools/gateway/parts/decoders/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;
using test::FakeBench;

namespace {

using Clock = std::chrono::steady_clock;

[[nodiscard]] rpc::DecodedMessage message(std::string decoder, std::uint64_t vrx = 0)
{
    rpc::DecodedMessage m;
    m.vrx = vrx;
    m.decoder = std::move(decoder);
    m.kind = "line";
    m.text = "CQ CQ";
    m.sample_rate = 48'000;
    return m;
}

[[nodiscard]] Command last_said(const FakeBench& bench)
{
    REQUIRE_FALSE(bench.said.empty());
    return *as_args(bench.said.back());
}

[[nodiscard]] std::size_t count(const FakeBench& bench, std::string_view call)
{
    return static_cast<std::size_t>(std::ranges::count_if(
        bench.engine.calls, [call](const std::string& c) { return c.starts_with(call); }));
}

[[nodiscard]] std::size_t running(const FakeBench& bench)
{
    return objects_arg(*as_args(bench.states.at("wideband")), "items")->size();
}

struct Fixture {
    std::unique_ptr<Part> part = make_decoders();
    FakeBench bench{*part};
    Clock::time_point now{};

    Fixture() { part->started(bench); }

    void settle()
    {
        part->tick(bench, now);
        now += 1s;
        part->tick(bench, now);
    }
    void restart()
    {
        part->stopped();
        bench.engine.wideband.clear();
        part->started(bench);
    }
};

}  // namespace

TEST_CASE("The published decoders examples are accepted or refused as they say", "[gateway][decoders]")
{
    fixtures::Cases cases;
    fixtures::add_decoders(cases);
    fixtures::check_cases(cases, decoders_operations());
}

TEST_CASE("What the part assumes of the decoders is so of the engine's own", "[gateway][decoders]")
{
    std::map<std::string, std::size_t> of_mode;
    for (const rpc::DecoderSpec& spec : rpc::decoder_registry()) {
        INFO(spec.name);
        capnp::MallocMessageBuilder builder;
        auto out = builder.initRoot<rpc::schema::DecoderInfo>();
        rpc::write_decoder_info(out, spec.name, spec.input, spec.description, spec.modes);
        rpc::DecoderInfo info;
        info.name = spec.name;
        info.input = spec.input;
        for (const auto mode : out.asReader().getModes()) {
            info.modes.emplace_back(mode.begin(), mode.size());
        }
        CHECK(reads_whole_band(info) == (spec.wideband_rate != 0));
        CHECK(spec.name.size() <= kMostDecoderNameBytes);
        if (only_frequency(spec.name)) {
            CHECK(spec.wideband_rate != 0);
        }
        for (const std::string& mode : info.modes) {
            ++of_mode[mode];
        }
    }
    // Every audio mode's own can all be on at once.
    CHECK(of_mode.at("usb") <= kMostDecoders);
    CHECK(of_mode.at("nfm") <= kMostDecoders);
    for (const std::string_view name :
         {"ble37", "ble38", "ble39", "gps_l1ca", "gps_l1c", "qzss_l1ca", "gps_l2c", "gps_l5",
          "glonass_l1of", "beidou_b1i", "gk2a_lrit", "goes_hrit"}) {
        INFO(name);
        CHECK(only_frequency(name).has_value());
        CHECK(rpc::find_decoder(name) != nullptr);
    }
}

TEST_CASE("listDecoders says what each reads and which voices are heard", "[gateway][decoders]")
{
    Fixture f;
    rpc::DecoderInfo cw;
    cw.name = "cw";
    cw.input = rpc::DecoderInput::RealAudio;
    cw.modes = {"cw"};
    rpc::DecoderInfo wide;
    wide.name = "ble37";
    wide.modes = {"raw", "p25p1", "dstar", "tetra", "dmr"};
    f.bench.engine.decoder_list = {cw, wide};
    rpc::VocoderPluginFile file;
    file.loaded = true;
    file.offers.push_back({.name = "a", .modes = {"dmr", "p25p1"}});
    f.bench.engine.vocoders.files = {file};

    auto done = f.bench.send("listDecoders");
    REQUIRE(done.has_value());
    auto reply = *as_args(done->json);
    const auto items = *objects_arg(reply, "decoders");
    REQUIRE(items.size() == 2);
    CHECK(items[0].get_bool("wideband") == false);
    CHECK(texts_arg(items[0], "modes") == std::vector<std::string>{"cw"});
    CHECK(items[1].get_bool("wideband") == true);
    CHECK(texts_arg(items[1], "modes")->empty());
    CHECK(texts_arg(reply, "voiceModes") == std::vector<std::string>{"p25p1", "dmr"});

    SECTION("an engine that does not say which voices")
    {
        f.bench.engine.vocoders.files[0].offers[0].modes.clear();
        CHECK_FALSE(given(*as_args(f.bench.send("listDecoders")->json), "voiceModes"));
        f.bench.engine.failing["vocoder_plugins"] = "no";
        CHECK_FALSE(given(*as_args(f.bench.send("listDecoders")->json), "voiceModes"));
    }
    SECTION("an engine that fails")
    {
        f.bench.engine.failing["decoders"] = "it broke";
        const auto refused = f.bench.send("listDecoders");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message ==
              "The engine refused that. The gateway's log says why.");
    }
}

TEST_CASE("setDecoders makes the list what it says", "[gateway][decoders]")
{
    Fixture f;
    const auto vrx = f.bench.add(100'100'000, rpc::Demod::Usb);
    const auto set = [&](std::string_view names) {
        return f.bench.send("setDecoders", std::format(R"({{"vrx":{},"names":{}}})", vrx, names));
    };

    auto done = set(R"(["rtty","psk31","rtty"])");
    REQUIRE(done.has_value());
    CHECK(done->json == set_decoders_json(vrx, {"rtty", "psk31"}));
    CHECK(f.bench.held.at(vrx).decoders == std::vector<std::string>{"rtty", "psk31"});
    CHECK(f.bench.decoders.at(vrx) == std::set<std::string>{"psk31", "rtty"});

    REQUIRE(set(R"(["psk31"])").has_value());
    CHECK(f.bench.decoders.at(vrx) == std::set<std::string>{"psk31"});

    SECTION("a refusal leaves what was there")
    {
        f.bench.engine.failing["subscribe_decoded"] = "there is no decoder called \"x\"";
        const auto refused = set(R"(["x"])");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == code::kRefused);
        CHECK(refused.error().message == "The engine has no decoder called x.");
        CHECK(f.bench.decoders.at(vrx) == std::set<std::string>{"psk31"});
        CHECK(f.bench.held.at(vrx).decoders == std::vector<std::string>{"psk31"});
    }
    SECTION("none")
    {
        REQUIRE(set("[]").has_value());
        CHECK(f.bench.decoders.at(vrx).empty());
        CHECK(f.bench.held.at(vrx).decoders.empty());
    }
    SECTION("a receiver that is gone")
    {
        f.bench.remove(vrx);
        const auto refused = set("[]");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == code::kGone);
    }
    SECTION("too many")
    {
        std::string names = "[\"a\"";
        for (std::size_t i = 0; i < kMostDecoders; ++i) {
            names += ",\"a\"";
        }
        const auto refused = set(names + "]");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == code::kBadArgs);
    }
}

namespace {

// The same bench, on which one decoder cannot be started. A FakeClient refuses
// all of them or none.
class PickyBench final : public Bench {
public:
    PickyBench(FakeBench& bench, std::string refused) : b(bench), no(std::move(refused)) {}

    Status want_decoder(std::string_view who, std::uint32_t vrx, const std::string& decoder,
                        bool on) override
    {
        if (on && decoder == no) {
            return fail("there is no such decoder");
        }
        return b.want_decoder(who, vrx, decoder, on);
    }

    rpc::Client* client() override { return b.client(); }
    const SourceState& radio() const override { return b.radio(); }
    std::vector<Placed> all() const override { return b.all(); }
    std::optional<Placed> receiver(std::uint32_t vrx) const override { return b.receiver(vrx); }
    std::optional<std::uint32_t> vrx_of(std::uint64_t id) const override { return b.vrx_of(id); }
    Answer<Receiver> change(std::uint32_t vrx,
                            const std::function<void(rpc::VrxParams&)>& edit) override
    {
        return b.change(vrx, edit);
    }
    Answer<Receiver> open(rpc::VrxParams params, std::int64_t hz) override
    {
        return b.open(params, hz);
    }
    Status close(std::uint32_t vrx, std::string_view cause, std::string reason) override
    {
        return b.close(vrx, cause, std::move(reason));
    }
    void mark(std::uint32_t vrx, const std::function<void(Receiver&)>& edit) override
    {
        b.mark(vrx, edit);
    }
    void refresh(std::uint32_t vrx) override { b.refresh(vrx); }
    void refresh_source() override { b.refresh_source(); }
    void remember(std::optional<bool> spur, std::optional<bool> loop) override
    {
        b.remember(spur, loop);
    }
    void show_detections(double confidence, double margin) override
    {
        b.show_detections(confidence, margin);
    }
    void want_passband(std::string_view who, std::uint32_t vrx, bool on) override
    {
        b.want_passband(who, vrx, on);
    }
    Feed wideband_feed(const std::string& decoder) override { return b.wideband_feed(decoder); }
    void pass_transcript(const rpc::Transcript& t) override { b.pass_transcript(t); }
    std::vector<std::string> wanted_decoders(std::string_view who,
                                             std::uint32_t vrx) const override
    {
        return b.wanted_decoders(who, vrx);
    }
    void tell(std::string_view key, std::string event, std::optional<std::string> change) override
    {
        b.tell(key, std::move(event), std::move(change));
    }
    void untell(std::string_view key) override { b.untell(key); }
    void say(std::string event) override { b.say(std::move(event)); }
    void image(ImageRows rows) override { b.image(std::move(rows)); }
    std::size_t images_waiting() const override { return b.images_waiting(); }
    Later later() override { return b.later(); }
    std::optional<std::string> kept(std::string_view name) const override { return b.kept(name); }
    Status keep(std::string_view name, std::optional<std::string> json) override
    {
        return b.keep(name, std::move(json));
    }
    const DesktopReaders& desktop() const override { return b.desktop(); }

private:
    FakeBench& b;
    std::string no;
};

}  // namespace

TEST_CASE("A list with one decoder that cannot start changes nothing", "[gateway][decoders]")
{
    Fixture f;
    const auto vrx = f.bench.add(100'100'000, rpc::Demod::Usb);
    REQUIRE(f.bench.send("setDecoders", std::format(R"({{"vrx":{},"names":["rtty"]}})", vrx)));

    PickyBench picky(f.bench, "bad");
    const auto parsed = parse_client_message(std::format(
        R"({{"id":1,"op":"setDecoders","args":{{"vrx":{},"names":["psk31","rtty","bad"]}}}})",
        vrx));
    REQUIRE(parsed.has_value());
    const auto refused = f.part->run(parsed->command, picky);
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message == "The engine refused that. The gateway's log says why.");
    CHECK(f.bench.decoders.at(vrx) == std::set<std::string>{"rtty"});
    CHECK(f.bench.held.at(vrx).decoders == std::vector<std::string>{"rtty"});
}

TEST_CASE("Messages are said only of decoders this part has", "[gateway][decoders]")
{
    Fixture f;
    const auto vrx = f.bench.add(100'100'000, rpc::Demod::Usb);
    REQUIRE(f.bench.send("setDecoders", std::format(R"({{"vrx":{},"names":["rtty"]}})", vrx)));

    f.part->decoded(f.bench, vrx, message("cw"), fixtures::kNoonNs);
    CHECK(f.bench.said.empty());

    auto m = message("rtty");
    m.dropped_before = 3;
    f.part->decoded(f.bench, vrx, m, fixtures::kNoonNs);
    const auto said = last_said(f.bench);
    CHECK(said.get_string("event") == "decoded");
    CHECK(said.get_u64("vrx") == vrx);
    CHECK_FALSE(given(said, "tap"));
    CHECK(said.get_u64("droppedBefore") == 3);
    CHECK(said.get_string("atNs") == "1767268800000000000");
    CHECK_FALSE(given(said, "truncated"));

    f.bench.remove(vrx);
    f.part->decoded(f.bench, vrx, m, fixtures::kNoonNs);
    CHECK(f.bench.said.size() == 1);
}

TEST_CASE("A decoder that says too much is counted, not sent", "[gateway][decoders]")
{
    Fixture f;
    const auto vrx = f.bench.add(100'100'000, rpc::Demod::Usb);
    REQUIRE(f.bench.send("setDecoders", std::format(R"({{"vrx":{},"names":["rtty"]}})", vrx)));
    for (std::uint64_t i = 0; i < kMostMessagesASecond + 5; ++i) {
        f.part->decoded(f.bench, vrx, message("rtty"), fixtures::kNoonNs);
    }
    CHECK(f.bench.said.size() == kMostMessagesASecond);
    f.part->decoded(f.bench, vrx, message("rtty"), fixtures::kNoonNs + 1'000'000'000);
    CHECK(last_said(f.bench).get_u64("droppedBefore") == 5);
}

TEST_CASE("Fields keep their kinds and order", "[gateway][decoders]")
{
    std::size_t room = kMostMessageBytes;
    bool cut = false;
    const std::string json = decoded_fields_json(
        {{"n", std::int64_t{-5}},
         {"most", std::int64_t{1} << 53},
         {"past", (std::int64_t{1} << 53) + 1},
         {"least", std::numeric_limits<std::int64_t>::min()},
         {"real", 1.5},
         {"none", std::numeric_limits<double>::infinity()},
         {"flag", true},
         {"text", std::string("a\"b")},
         {"bytes", std::vector<std::uint8_t>{0x00, 0xAB}}},
        room, cut);
    CHECK_FALSE(cut);
    CHECK(json ==
          R"([{"key":"n","value":-5},{"key":"most","value":9007199254740992},)"
          R"({"key":"past","value":"9007199254740993"},)"
          R"({"key":"least","value":"-9223372036854775808"},{"key":"real","value":1.5},)"
          R"({"key":"none","value":null},{"key":"flag","value":true},)"
          R"({"key":"text","value":"a\"b"},{"key":"bytes","value":{"hex":"00ab"}}])");
}

TEST_CASE("One message has a bound", "[gateway][decoders]")
{
    rpc::DecodedMessage m = message("rtty");
    SECTION("a long text, cut between characters")
    {
        m.text = "a";
        while (m.text.size() <= kMostTextBytes) {
            m.text += "\xC3\xA9";
        }
        const auto event = *as_args(decoded_event(1, 0, m, 0, 0));
        CHECK(event.get_bool("truncated") == true);
        const std::string text(value_of(event, "text")->getString().cStr());
        CHECK(text.size() <= kMostTextBytes);
        CHECK(text.ends_with("\xC3\xA9"));
    }
    SECTION("many fields")
    {
        for (std::size_t i = 0; i < kMostFields + 1; ++i) {
            m.fields.push_back({"k", std::int64_t{1}});
        }
        const auto event = *as_args(decoded_event(1, 0, m, 0, 0));
        CHECK(event.get_bool("truncated") == true);
        CHECK(objects_arg(event, "fields")->size() == kMostFields);
    }
    SECTION("long fields")
    {
        for (int i = 0; i < 20; ++i) {
            m.fields.push_back({"b", std::vector<std::uint8_t>(100'000, 0xFF)});
            m.fields.push_back({"t", std::string(100'000, 'x')});
        }
        const std::string json = decoded_event(1, 0, m, 0, 0);
        CHECK(as_args(json)->get_bool("truncated") == true);
        CHECK(json.size() < kMostMessageBytes + 4096);
    }
}

TEST_CASE("A decoder on the whole band starts, moves and stops", "[gateway][decoders]")
{
    Fixture f;
    CHECK(running(f.bench) == 0);
    const auto on = f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":100500000})");
    REQUIRE(on.has_value());
    CHECK(on->json == wideband_json({"dab", 1, 100'500'000, 2'400'000}));
    CHECK(f.bench.engine.called("subscribe_wideband_decoded dab 500000"));
    CHECK(running(f.bench) == 1);

    f.bench.engine.wideband.at("dab").message(message("dab", 1));
    CHECK(last_said(f.bench).get_u64("tap") == 1);
    CHECK_FALSE(given(last_said(f.bench), "vrx"));
    // From a subscription there was before.
    f.bench.engine.wideband.at("dab").message(message("dab", 77));
    CHECK(f.bench.said.size() == 1);

    SECTION("the same again asks nothing of the engine")
    {
        REQUIRE(f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":100500000})"));
        CHECK(count(f.bench, "subscribe_wideband") == 1);
    }
    SECTION("another frequency, under the same number")
    {
        const auto moved =
            f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":99500000})");
        REQUIRE(moved.has_value());
        CHECK(as_args(moved->json)->get_u64("tap") == 1);
        CHECK(f.bench.engine.called("subscribe_wideband_decoded dab -500000"));
        CHECK(f.bench.engine.called("unsubscribe_decoded 1 dab"));
    }
    SECTION("a refused move leaves it where it was")
    {
        f.bench.engine.failing["subscribe_wideband_decoded"] = "no";
        CHECK_FALSE(f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":99500000})"));
        CHECK(count(f.bench, "unsubscribe_decoded") == 0);
        CHECK(running(f.bench) == 1);
    }
    SECTION("off, and off again")
    {
        const auto off = f.bench.send("widebandDecode", R"({"decoder":"dab","on":false})");
        REQUIRE(off.has_value());
        CHECK(off->json == wideband_off_json("dab"));
        CHECK(f.bench.engine.called("unsubscribe_decoded 1 dab"));
        CHECK(running(f.bench) == 0);
        CHECK(f.bench.send("widebandDecode", R"({"decoder":"dab","on":false})").has_value());
        f.bench.engine.wideband.at("dab").message(message("dab", 1));
        CHECK(f.bench.said.size() == 1);
    }
    SECTION("the engine ends it")
    {
        f.bench.engine.wideband.at("dab").ended("the dab decoder stopped");
        CHECK(last_said(f.bench).get_string("event") == "widebandEnded");
        CHECK(last_said(f.bench).get_string("reason") ==
              "The decoder stopped. The gateway's log says why.");
        CHECK(running(f.bench) == 0);
        CHECK(count(f.bench, "unsubscribe_decoded") == 0);
    }
    SECTION("the end of an earlier subscription ends nothing")
    {
        const auto earlier = f.bench.engine.wideband.at("dab").ended;
        REQUIRE(f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":99500000})"));
        earlier("too late");
        CHECK(running(f.bench) == 1);
    }
    SECTION("the client leaves")
    {
        f.part->leaving(f.bench);
        CHECK(f.bench.engine.called("unsubscribe_decoded 1 dab"));
        f.part->stopped();
        f.part->reset();
        f.part->started(f.bench);
        CHECK(running(f.bench) == 0);
        CHECK(count(f.bench, "subscribe_wideband") == 1);
    }
}

TEST_CASE("Without a frequency it is the signal's own, or the centre", "[gateway][decoders]")
{
    Fixture f;
    auto done = f.bench.send("widebandDecode", R"({"decoder":"dab","on":true})");
    REQUIRE(done.has_value());
    CHECK(as_args(done->json)->get_i64("hz") == 100'000'000);

    const auto refused = f.bench.send("widebandDecode", R"({"decoder":"gps_l1ca","on":true})");
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().code == code::kRefused);
    CHECK(refused.error().message == "1575.42 MHz is outside the band the radio is receiving.");

    f.bench.source_now.center_hz = 1'575'000'000;
    REQUIRE(f.bench.send("widebandDecode", R"({"decoder":"gps_l1ca","on":true})").has_value());
    CHECK(f.bench.engine.called("subscribe_wideband_decoded gps_l1ca 420000"));
}

TEST_CASE("Refusals of a decoder on the whole band", "[gateway][decoders]")
{
    Fixture f;
    SECTION("the engine's, in the gateway's words")
    {
        f.bench.engine.failing["subscribe_wideband_decoded"] =
            "subscribe_wideband_decoded: remote exception: the rtty decoder reads a receiver, not "
            "the source's own stream";
        const auto refused = f.bench.send("widebandDecode", R"({"decoder":"rtty","on":true})");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message ==
              "The rtty decoder works on a receiver, not on the whole band.");
        CHECK(running(f.bench) == 0);
    }
    SECTION("no radio")
    {
        f.bench.source_now = {};
        const auto refused = f.bench.send("widebandDecode", R"({"decoder":"dab","on":true})");
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().code == code::kNoSource);
    }
    SECTION("one too many")
    {
        for (std::size_t i = 0; i < kMostTaps; ++i) {
            REQUIRE(f.bench.send("widebandDecode",
                                 std::format(R"({{"decoder":"d{}","on":true}})", i)));
        }
        CHECK_FALSE(f.bench.send("widebandDecode", R"({"decoder":"more","on":true})"));
        CHECK(running(f.bench) == kMostTaps);
    }
}

TEST_CASE("A decoder on the whole band stays at its frequency", "[gateway][decoders]")
{
    Fixture f;
    REQUIRE(f.bench.send("widebandDecode", R"({"decoder":"dab","on":true,"hz":100500000})"));
    const auto move = [&f](std::int64_t hz) {
        f.bench.source_now.center_hz = hz;
        f.part->source_changed(f.bench);
    };

    SECTION("when the centre moves, once it has come to rest")
    {
        move(100'200'000);
        CHECK(f.bench.engine.called("unsubscribe_decoded 1 dab"));
        f.part->tick(f.bench, f.now);
        f.now += 200ms;
        f.part->tick(f.bench, f.now);
        CHECK(count(f.bench, "subscribe_wideband") == 1);
        move(100'300'000);
        f.settle();
        CHECK(count(f.bench, "subscribe_wideband") == 2);
        CHECK(f.bench.engine.called("subscribe_wideband_decoded dab 200000"));
        CHECK(running(f.bench) == 1);
        f.bench.engine.wideband.at("dab").message(message("dab", 2));
        CHECK(last_said(f.bench).get_u64("tap") == 1);
    }
    SECTION("until that is outside the band")
    {
        move(200'000'000);
        CHECK(f.bench.said.empty());
        f.settle();
        CHECK(last_said(f.bench).get_string("event") == "widebandEnded");
        CHECK(running(f.bench) == 0);
    }
    SECTION("until the radio is closed")
    {
        f.bench.source_now = {};
        f.part->source_changed(f.bench);
        CHECK(last_said(f.bench).get_string("event") == "widebandEnded");
        CHECK(running(f.bench) == 0);
        // What the engine says of it comes after.
        f.bench.engine.wideband.at("dab").ended("the source closed");
        CHECK(f.bench.said.size() == 1);
    }
    SECTION("until there is another radio")
    {
        ++f.bench.source_now.epoch;
        f.part->source_changed(f.bench);
        CHECK(running(f.bench) == 0);
    }
    SECTION("through a restart")
    {
        f.restart();
        CHECK(count(f.bench, "subscribe_wideband") == 2);
        CHECK(f.bench.said.empty());
        CHECK(running(f.bench) == 1);
    }
    SECTION("unless the restarted engine refuses it")
    {
        f.bench.engine.failing["subscribe_wideband_decoded"] = "no";
        f.restart();
        CHECK(last_said(f.bench).get_string("reason") ==
              "The engine refused that. The gateway's log says why.");
        CHECK(running(f.bench) == 0);
    }
}

TEST_CASE("What a decoder says is cut and made text", "[gateway][decoders]")
{
    const std::string bad = test::hostile();
    rpc::DecodedMessage m;
    m.decoder = m.kind = m.text = bad;
    m.fields.assign(5'000, {bad, bad});
    test::check_sound(decoded_event(1, 0, m, 0, 0), 256 * 1024);

    rpc::DecoderInfo d;
    d.name = "own";
    d.description = bad;
    test::check_sound(decoders_json({d}, {}), 4 * 1024);
    test::check_sound(wideband_ended_event({}, bad), 4 * 1024);
}
