#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <string>
#include <thread>

#include "tests/gateway/support/cases.h"
#include "tests/gateway/support/fake_bench.h"
#include "tests/gateway/support/hostile.h"
#include "tools/gateway/parts/speech/part.h"
#include "tools/gateway/parts/speech/transcripts.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;
using State = rpc::TranscriptionModelState;

namespace {

struct Rig {
    std::unique_ptr<Part> part = make_speech();
    test::FakeBench bench{*part};
    Part::Clock::time_point now = Part::Clock::now();

    void tick()
    {
        now += 1s;
        part->tick(bench, now);
    }
    // The engine goes and another one comes, with other numbers.
    void restart()
    {
        part->stopped();
        bench.engine.on_transcript = nullptr;
        for (const auto& [vrx, held] : bench.held) {
            bench.renumber(vrx);
        }
        bench.engine.calls.clear();
        part->started(bench);
    }
    void saved_on_desktop(std::string value)
    {
        bench.readers.settings = [value](std::string_view group, std::string_view name) {
            return group == "speech" && name == "transcribe" ? std::optional(value) : std::nullopt;
        };
    }
    [[nodiscard]] auto count(std::string_view call) const
    {
        return std::ranges::count(bench.engine.calls, call);
    }
    [[nodiscard]] webgate::Command status() const
    {
        return as_args(bench.states.at("transcriptionStatus")).value();
    }
    [[nodiscard]] std::string choose(std::uint32_t vrx, std::string_view name)
    {
        const auto done = bench.send(
            "setVrxTranscribe", std::format(R"({{"vrx":{},"choice":"{}"}})", vrx, name));
        return done ? "" : std::string(done.error().code);
    }
    [[nodiscard]] std::string told(std::uint32_t vrx, int choice) const
    {
        return std::format("set_vrx_transcribe {} {}", bench.engine_ids.at(vrx), choice);
    }
};

[[nodiscard]] rpc::Transcript heard(std::uint64_t engine, std::uint64_t sequence = 1)
{
    rpc::Transcript t;
    t.vrx = engine;
    t.sequence = sequence;
    t.text = "go ahead";
    t.mode = "nfm";
    t.sample_rate = 48'000;
    t.start_sample = 0;
    t.end_sample = 96'000;
    t.latency_ms = 1'000.0;
    return t;
}

}  // namespace

TEST_CASE("The published speech examples are accepted or refused as they say", "[gateway][speech]")
{
    fixtures::Cases cases;
    fixtures::add_speech(cases);
    fixtures::check_cases(cases, speech_operations());
}

TEST_CASE("An engine nobody has set is left as it is", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    rig.tick();
    CHECK(rig.count("set_transcription true") == 0);
    CHECK(rig.count("set_transcription false") == 0);
    CHECK(rig.count("subscribe_transcripts") == 1);
    CHECK_FALSE(*rig.status().get_bool("enabled"));
    CHECK(*rig.status().get_string("state") == "absent");
    CHECK_FALSE(rig.status().has("fault"));

    rig.part->leaving(rig.bench);
    CHECK(rig.count("unsubscribe_transcripts") == 1);
    CHECK(rig.count("set_transcription false") == 0);
}

TEST_CASE("The desktop's switch holds until the client has its own", "[gateway][speech]")
{
    Rig rig;
    rig.saved_on_desktop("true");
    SECTION("the desktop's")
    {
        rig.part->started(rig.bench);
        CHECK(rig.count("set_transcription true") == 1);
        CHECK(rig.bench.stored.empty());
    }
    SECTION("the client's")
    {
        rig.bench.stored["speech:on"] = "false";
        rig.part->started(rig.bench);
        CHECK(rig.count("set_transcription true") == 0);
    }
}

TEST_CASE("setTranscription switches, answers with the status and is kept", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    rig.bench.engine.transcription.enabled = true;
    rig.bench.engine.transcription.model_state = State::Downloading;
    rig.bench.engine.transcription.bytes_done = 469;
    rig.bench.engine.transcription.bytes_total = 1'000;

    const auto done = rig.bench.send("setTranscription", R"({"on":true})");
    REQUIRE(done.has_value());
    const auto reply = as_args(done->json).value();
    CHECK(*reply.get_bool("enabled"));
    CHECK(*reply.get_string("state") == "downloading");
    CHECK(*reply.get_double("downloadFraction") == 0.46);
    CHECK(rig.bench.stored.at("speech:on") == "true");
    CHECK(*rig.status().get_string("state") == "downloading");

    // Again on a new engine, which comes up with it off.
    rig.bench.engine.transcription = {};
    rig.restart();
    CHECK(rig.count("set_transcription true") == 1);

    // Off again when the client goes, as it was before it came.
    rig.part->leaving(rig.bench);
    CHECK(rig.count("set_transcription false") == 1);

    // The choice comes back with the client.
    rig.part->stopped();
    rig.part->reset();
    rig.bench.engine.calls.clear();
    rig.part->started(rig.bench);
    CHECK(rig.count("set_transcription true") == 1);
}

TEST_CASE("A switch that was on before the client is put back on", "[gateway][speech]")
{
    Rig rig;
    rig.bench.engine.transcription.enabled = true;
    rig.part->started(rig.bench);
    REQUIRE(rig.bench.send("setTranscription", R"({"on":false})").has_value());
    rig.bench.engine.calls.clear();
    rig.part->leaving(rig.bench);
    CHECK(rig.count("set_transcription true") == 1);
}

TEST_CASE("A switch the engine refuses is reported and not kept", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    rig.bench.engine.failing["set_transcription"] = "no recogniser here";
    const auto done = rig.bench.send("setTranscription", R"({"on":true})");
    REQUIRE_FALSE(done.has_value());
    CHECK(done.error().code == code::kRefused);
    CHECK(done.error().message == "The engine refused that. The gateway's log says why.");
    CHECK(rig.bench.stored.empty());

    // One that is kept from before is tried once and said.
    rig.bench.stored["speech:on"] = "true";
    rig.part->stopped();
    rig.part->reset();
    rig.bench.engine.calls.clear();
    rig.part->started(rig.bench);
    rig.tick();
    rig.tick();
    CHECK(rig.count("set_transcription true") == 1);
    CHECK(*rig.status().get_string("fault") ==
          "The engine refused that. The gateway's log says why.");
}

TEST_CASE("The status is polled and told when it changes", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto before = rig.bench.told.size();
    rig.tick();
    CHECK(rig.bench.told.size() == before);

    auto& status = rig.bench.engine.transcription;
    status.enabled = true;
    status.model_state = State::Loading;
    rig.tick();
    CHECK(rig.bench.told.size() == before + 1);

    // Twice a second while the model is on its way, else once.
    status.model_state = State::Ready;
    rig.part->tick(rig.bench, rig.now + 400ms);
    CHECK(*rig.status().get_string("state") == "loading");
    rig.now += 500ms;
    rig.part->tick(rig.bench, rig.now);
    CHECK(*rig.status().get_string("state") == "ready");
    status.queued = 3;
    rig.part->tick(rig.bench, rig.now + 600ms);
    CHECK(*rig.status().get_u64("queued") == 0);
    rig.tick();
    CHECK(*rig.status().get_u64("queued") == 3);

    rig.bench.engine.failing["transcription_status"] = "lost";
    rig.tick();
    CHECK(*rig.status().get_string("fault") ==
          "The engine refused that. The gateway's log says why.");
    CHECK(*rig.status().get_u64("queued") == 3);
    rig.bench.engine.failing.clear();
    rig.tick();
    CHECK_FALSE(rig.status().has("fault"));
}

TEST_CASE("A receiver's choice outlives its number and the engine", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.part->receivers_changed(rig.bench);

    const auto done = rig.bench.send("setVrxTranscribe",
                                     std::format(R"({{"vrx":{},"choice":"off"}})", vrx));
    REQUIRE(done.has_value());
    REQUIRE(done->receiver.has_value());
    CHECK(done->receiver->vrx == vrx);
    CHECK(rig.count(rig.told(vrx, 2)) == 1);

    // Nothing to say again while it is the same one.
    rig.part->receivers_changed(rig.bench);
    CHECK(rig.count(rig.told(vrx, 2)) == 1);

    rig.bench.renumber(vrx);
    rig.part->receivers_changed(rig.bench);
    CHECK(rig.count(rig.told(vrx, 2)) == 1);

    rig.restart();
    CHECK(rig.count(rig.told(vrx, 2)) == 1);

    // Another client starts with none.
    rig.part->stopped();
    rig.part->reset();
    rig.bench.renumber(vrx);
    rig.part->started(rig.bench);
    CHECK(rig.count(rig.told(vrx, 2)) == 0);
}

TEST_CASE("A choice for a receiver that is not there, or that the engine refuses", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    CHECK(rig.choose(7, "on") == code::kGone);
    CHECK(rig.choose(7, "maybe") == code::kBadArgs);

    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.bench.engine.failing["set_vrx_transcribe"] = "no";
    CHECK(rig.choose(vrx, "on") == code::kRefused);
    rig.bench.engine.failing.clear();
    rig.bench.renumber(vrx);
    rig.part->receivers_changed(rig.bench);
    CHECK(rig.count(rig.told(vrx, 1)) == 0);

    CHECK(rig.choose(vrx, "on").empty());
    rig.bench.remove(vrx);
    rig.part->receivers_changed(rig.bench);
    CHECK(rig.choose(vrx, "on") == code::kGone);
}

TEST_CASE("A receiver that stays when the client goes gets its choice back", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto own = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    const auto other = rig.bench.add(100'200'000, rpc::Demod::Nfm);
    rig.bench.held.at(other).opened_by = "other";
    CHECK(rig.choose(own, "off").empty());
    CHECK(rig.choose(other, "off").empty());
    rig.part->leaving(rig.bench);
    CHECK(rig.count(rig.told(own, 0)) == 0);
    CHECK(rig.count(rig.told(other, 0)) == 1);
}

TEST_CASE("A transcript is said on the lane, once, and brought to every part", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.part->receivers_changed(rig.bench);
    rig.bench.engine.stats.write_index = 24'000'000;  // 10 s at 2.4 MHz

    rpc::Transcript t = heard(rig.bench.engine_ids.at(vrx));
    t.source_start = 14'400'000;
    t.source_end = 19'200'000;
    std::thread([&] { rig.bench.engine.on_transcript(t); }).join();
    CHECK(rig.bench.said.empty());
    rig.bench.run_later();
    REQUIRE(rig.bench.said.size() == 1);
    CHECK(rig.bench.passed.size() == 1);

    const auto event = as_args(rig.bench.said[0]).value();
    CHECK(*event.get_string("event") == "transcript");
    CHECK(*event.get_u64("vrx") == vrx);
    CHECK(*event.get_string("text") == "go ahead");
    CHECK_FALSE(event.has("talkgroup"));
    CHECK_FALSE(event.has("fields"));
    const auto from = decimal_arg(event, "startNs").value();
    const auto to = decimal_arg(event, "endNs").value();
    CHECK(to - from == 2'000'000'000);
}

TEST_CASE("A transcript of a call carries its talkgroup's name", "[gateway][speech]")
{
    Rig rig;
    rig.bench.readers.settings = [](std::string_view group, std::string_view name) {
        return group == "trunk" && name == "aliases" ? std::optional<std::string>("1201=Dispatch")
                                                     : std::nullopt;
    };
    rig.part->started(rig.bench);
    rpc::Transcript t = heard(1);
    t.mode = "p25p1";
    t.fields = {{"nac", std::int64_t{0x293}}, {"talkgroup", std::int64_t{1201}}};
    rig.bench.engine.on_transcript(t);
    rig.bench.run_later();
    REQUIRE(rig.bench.said.size() == 1);
    const auto event = as_args(rig.bench.said[0]).value();
    CHECK(*event.get_u64("talkgroup") == 1201);
    CHECK(*event.get_string("alias") == "Dispatch");
    CHECK(rig.bench.said[0].find(R"("fields":[{"key":"nac","value":659},)") != std::string::npos);
}

TEST_CASE("Transcripts that wait are bounded and the loss is counted", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    for (std::uint64_t i = 1; i <= 100; ++i) {
        rpc::Transcript t = heard(1, i);
        t.dropped_before = i == 1 ? 5 : 0;
        rig.bench.engine.on_transcript(t);
    }
    rig.bench.run_later();
    REQUIRE(rig.bench.said.size() == 64);
    const auto first = as_args(rig.bench.said[0]).value();
    CHECK(*first.get_u64("sequence") == 37);
    CHECK(*first.get_u64("droppedBefore") == 41);
    CHECK(*as_args(rig.bench.said[1])->get_u64("droppedBefore") == 0);

    // And the next one wakes the lane again.
    rig.bench.engine.on_transcript(heard(1, 101));
    rig.bench.run_later();
    CHECK(rig.bench.said.size() == 65);
}

TEST_CASE("Words of a receiver that has gone still name it", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::P25p1);
    rig.part->receivers_changed(rig.bench);
    const auto engine = rig.bench.engine_ids.at(vrx);
    rig.bench.remove(vrx, "callEnded");
    rig.bench.engine.on_transcript(heard(engine));
    rig.bench.engine.on_transcript(heard(9'999));
    rig.bench.run_later();
    REQUIRE(rig.bench.said.size() == 2);
    CHECK(*as_args(rig.bench.said[0])->get_u64("vrx") == vrx);
    CHECK_FALSE(as_args(rig.bench.said[1])->has("vrx"));
}

TEST_CASE("What an earlier subscription still brings is not said", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto old = rig.bench.engine.on_transcript;
    old(heard(1));
    rig.restart();
    rig.bench.run_later();
    CHECK(rig.bench.said.empty());
    CHECK(rig.count("subscribe_transcripts") == 1);
}

TEST_CASE("A stream the engine ends is asked for again with the switch", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    rig.bench.engine.on_transcript(heard(1));
    rig.bench.engine.on_transcripts_ended("too slow");
    rig.bench.run_later();
    CHECK(rig.bench.said.size() == 1);
    CHECK(*rig.status().get_string("fault") ==
          "The engine ended the transcripts. The gateway's log says why.");
    rig.tick();
    CHECK(rig.count("subscribe_transcripts") == 1);

    REQUIRE(rig.bench.send("setTranscription", R"({"on":true})").has_value());
    CHECK(rig.count("subscribe_transcripts") == 2);
    CHECK_FALSE(rig.status().has("fault"));
}

TEST_CASE("Words from a replay are dated by the replay", "[gateway][speech]")
{
    Rig rig;
    rig.part->started(rig.bench);
    const auto vrx = rig.bench.add(100'100'000, rpc::Demod::Nfm);
    rig.bench.held.at(vrx).params.timeshift_replay = true;
    rig.part->receivers_changed(rig.bench);
    rig.bench.engine.extent.replaying = true;
    rig.bench.engine.extent.replay_ns = fixtures::kNoonNs;
    rig.bench.engine.extent.replay_speed = 2.0;
    rig.bench.engine.on_transcript(heard(rig.bench.engine_ids.at(vrx)));
    rig.bench.run_later();
    REQUIRE(rig.bench.said.size() == 1);
    const auto event = as_args(rig.bench.said[0]).value();
    CHECK(*decimal_arg(event, "endNs") == fixtures::kNoonNs - 2'000'000'000);
    CHECK(*decimal_arg(event, "startNs") == fixtures::kNoonNs - 4'000'000'000);
}

TEST_CASE("When a transcript was spoken", "[gateway][speech]")
{
    rpc::Transcript t = heard(1);
    t.source_start = 1'000;
    t.source_end = 3'000;
    const auto by_index = spoken_at(t, fixtures::kNoonNs, SourceNow{4'000, 1'000});
    CHECK(by_index.start_ns == fixtures::kNoonNs - 3'000'000'000);
    CHECK(by_index.end_ns == fixtures::kNoonNs - 1'000'000'000);

    // Another source since, no source, or nonsense: by the recogniser's delay.
    for (const std::optional<SourceNow> source :
         {std::optional(SourceNow{2'000, 1'000}), std::optional(SourceNow{4'000, 0}),
          std::optional(SourceNow{~std::uint64_t{0}, 1}), std::optional<SourceNow>()}) {
        const auto by_delay = spoken_at(t, fixtures::kNoonNs, source);
        CHECK(by_delay.end_ns == fixtures::kNoonNs - 1'000'000'000);
        CHECK(by_delay.start_ns == fixtures::kNoonNs - 3'000'000'000);
    }
}

TEST_CASE("The talkgroup and system of a transcript", "[gateway][speech]")
{
    rpc::Transcript t = heard(1);
    CHECK_FALSE(talkgroup_of(t).has_value());
    CHECK(system_of(t).empty());
    t.mode = "p25p1";
    t.fields = {{"nac", std::int64_t{0x293}}, {"talkgroup", std::int64_t{1201}}};
    CHECK(talkgroup_of(t) == 1201U);
    CHECK(system_of(t) == "NAC 293");
    t.fields = {{"talkgroup", std::int64_t{-1}}};
    CHECK_FALSE(talkgroup_of(t).has_value());
}

TEST_CASE("A transcript is cut and made text", "[gateway][speech]")
{
    const std::string bad = test::hostile();
    rpc::Transcript t;
    t.text = t.mode = bad;
    // A key that comes twice stays twice, in its order.
    t.fields = {{"nac", std::int64_t{1}}, {"nac", std::int64_t{2}}, {bad, bad}};
    const std::string json = transcript_event(1, t, {}, std::string("Fire"));
    test::check_sound(json, 80 * 1024);
    CHECK(json.find(R"({"key":"nac","value":1},{"key":"nac","value":2})") != std::string::npos);

    t.fields.assign(5'000, {bad, bad});
    test::check_sound(transcript_event(1, t, {}, {}), 80 * 1024);

    rpc::TranscriptionStatus status;
    status.model_name = status.detail = bad;
    test::check_sound(transcription_status_event(status, {}), 4 * 1024);
    test::check_sound(transcription_status_event(status, bad), 4 * 1024);
}
