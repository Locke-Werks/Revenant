// What the hub and the radio do for a part, against a scripted engine: the
// commands reach it, what it tells is kept for a client that comes back, and
// what it wants from the engine outlives a receiver's mode and the engine.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "tests/gateway/support/fake_client.h"
#include "tests/support/temp_path.h"
#include "tools/gateway/hub.h"
#include "tools/gateway/parts/bursts/part.h"

using namespace revenant;
using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

constexpr Argument kEcho[] = {{"text", Kind::Text, true, 0, 16}};
constexpr Operation kOps[] = {{"echo", kEcho}, {"fetch", {}, true}, {"addOne"}};

// Notes what it hears, and does on the lane what a test asks for.
class Probe final : public Part {
public:
    std::vector<std::string> log;  // on the lane

    std::string_view name() const override { return "probe"; }
    std::span<const Operation> operations() const override { return kOps; }

    Answer<Outcome> run(const webgate::Command& c, Bench& bench) override
    {
        if (c.op == "addOne") {
            auto opened = bench.open({}, 100'250'000);
            if (!opened) {
                return std::unexpected(opened.error());
            }
            return Outcome{.receiver = *opened};
        }
        bench.tell("echo", std::format(R"({{"event":"echo","text":"{}"}})", *c.get_string("text")),
                   R"({"event":"echo","changed":true})");
        return Outcome{.json = R"({"done":true})"};
    }
    Answer<Job> begin(const webgate::Command&, Bench&) override
    {
        return Job{.work = [](rpc::Client& client) -> Answer<std::string> {
                       return client.info() ? Answer<std::string>("fetched")
                                            : refuse(code::kRefused, "no");
                   },
                   .after = [](Answer<std::string> got, Bench&) -> Answer<Outcome> {
                       return Outcome{.json = std::format(R"({{"got":"{}"}})", *got)};
                   }};
    }
    void started(Bench& bench) override
    {
        log.push_back("started");
        bench.tell("greeting", R"({"event":"greeting"})");
    }
    void stopped() override { log.push_back("stopped"); }
    void reset() override
    {
        log.push_back("reset");
        ++resets;
    }
    std::atomic<int> resets = 0;
    void leaving(Bench&) override { log.push_back("leaving"); }
    void receivers_changed(Bench&) override { log.push_back("receivers"); }
    void source_changed(Bench&) override { log.push_back("source"); }
    void receiver_gone(Bench&, std::uint32_t vrx, std::string_view cause) override
    {
        log.push_back(std::format("gone {} {}", vrx, cause));
    }
    void commanded(Bench&, const webgate::Command& c, const Outcome&) override
    {
        log.push_back("commanded " + c.op);
    }
    void decoded(Bench&, std::uint32_t vrx, const rpc::DecodedMessage& m, std::int64_t) override
    {
        log.push_back(std::format("decoded {} {} {}", vrx, m.text, m.dropped_before));
    }
    void decoder_ended(Bench&, std::uint32_t vrx, const std::string& d, const std::string&) override
    {
        log.push_back(std::format("ended {} {}", vrx, d));
    }
    void passband(Bench&, std::uint32_t vrx, const rpc::PassbandFrame&, std::int64_t) override
    {
        log.push_back(std::format("passband {}", vrx));
    }
    std::optional<Answer<std::string>> source_address(Bench&, const std::string& uri,
                                                      const StatedValues& stated) override
    {
        if (uri == "file:bare") {
            log.push_back(std::format("stated {} {} {}", stated.center_hz.value_or(-1),
                                      stated.rate.value_or(-1), stated.format));
        }
        if (uri == "file:known" || (uri == "file:bare" && stated.any())) {
            return Answer<std::string>("file:C:/Recordings/known.cs16");
        }
        return std::nullopt;
    }
    bool detecting = false;
    bool wants_detections() const override { return detecting; }
    void detections(Bench&, const rpc::DetectionList& list, std::uint64_t) override
    {
        log.push_back(std::format("detections {}", list.detections.size()));
        for (const rpc::Detection& d : list.detections) {
            log.push_back(std::format("detection at {}", d.center_hz));
        }
    }
    Clock::time_point ticked{};
    std::function<void(Bench&)> todo;
    void tick(Bench& bench, Clock::time_point) override
    {
        const std::unique_lock lock(mutex);
        if (todo) {
            todo(bench);
            todo = nullptr;
            finished.notify_all();
        }
    }
    std::mutex mutex;
    std::condition_variable finished;
};

struct PhoneLine final : Line {
    void wake() override {}
    void finish(std::string_view reason) override { ended = reason; }
    std::string ended;
};

struct Rig {
    std::filesystem::path folder = revenant::test::unique_temp_path("revenant-gateway-parts");
    std::mutex mutex;
    std::condition_variable posted;
    std::deque<std::function<void()>> tasks;
    std::vector<gateway::test::FakeClient*> clients;  // the lane's, newest last
    std::unique_ptr<DeviceStore> devices;
    Probe* probe = nullptr;
    std::unique_ptr<Hub> hub;
    std::vector<std::string> received;  // JSON the client got
    std::vector<Device> paired;
    std::uint64_t next_id = 100;
    // The desktop's stored settings, by "group/name", as they are at the start.
    std::map<std::string, std::string> desktop;
    // What the engine was started with, and what the next one is to be.
    std::optional<bool> running_high_rate;
    std::optional<bool> own_high_rate;

    explicit Rig(HubTiming timing = {}, std::map<std::string, std::string> stored = {})
        : desktop(std::move(stored))
    {
        std::filesystem::create_directories(folder);
        devices = std::move(*DeviceStore::open(folder));
        for (const char* name : {"One", "Two"}) {
            paired.push_back(*devices->pair(SigningKey::generate().public_key(), name, 1));
        }
        RadioConfig config;
        config.connect = [this](rpc::LoginMode, const std::string&) -> Expected<ClientPtr> {
            auto client = std::make_unique<gateway::test::FakeClient>();
            rpc::SourceDescriptor d;
            d.uri = "synthetic:";
            client->descriptor = d;
            client->engine_info.source_center = 100'000'000;
            client->engine_info.source_rate = 2'400'000;
            client->engine_info.source_epoch = 1;
            const std::lock_guard lock(mutex);
            clients.push_back(client.get());
            return ClientPtr(std::move(client));
        };
        config.observe = []() -> Expected<ClientPtr> { return fail("nothing to see"); };
        config.choose_high_rate_audio = [this](std::optional<bool> own) { own_high_rate = own; };
        config.high_rate_audio = [this] { return running_high_rate; };
        const auto read = [this](std::string_view group, std::string_view name) {
            const auto it = desktop.find(std::format("{}/{}", group, name));
            return it == desktop.end() ? std::nullopt : std::optional(it->second);
        };
        const auto display = [read](std::string_view name) { return read("display", name); };
        const auto nothing = [](std::string_view) { return std::optional<std::string>(); };
        auto part = std::make_unique<Probe>();
        probe = part.get();
        Parts parts;
        parts.push_back(std::move(part));
        parts.push_back(make_bursts());
        hub = std::make_unique<Hub>(
            std::move(config), timing, *devices, DesktopReaders{display, nothing, read},
            [this](std::function<void()> task) {
                {
                    const std::lock_guard lock(mutex);
                    tasks.push_back(std::move(task));
                }
                posted.notify_all();
            },
            std::move(parts));
    }
    ~Rig()
    {
        hub->stop();
        hub->join();
        hub.reset();
        devices.reset();
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }

    LineId attach(std::size_t who, PhoneLine& line, std::string resume = {})
    {
        Opened opened;
        opened.device = paired[who];
        opened.id = next_id++;
        opened.resume = std::move(resume);
        return hub->attach(opened, {}, line);
    }

    // The loop's own work until something is so, or not within 5 s. The client
    // takes what waits for it, unless it is one that does not read.
    [[nodiscard]] bool until(PhoneLine& line, const std::function<bool()>& so, bool reads = true)
    {
        const auto end = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < end) {
            std::deque<std::function<void()>> batch;
            {
                std::unique_lock lock(mutex);
                posted.wait_for(lock, 10ms, [this] { return !tasks.empty(); });
                batch.swap(tasks);
            }
            for (auto& task : batch) {
                task();
            }
            hub->tick(Hub::Clock::now());
            while (auto frame = reads ? line.queue.next() : std::nullopt) {
                if ((*frame)[4] == 0) {
                    received.emplace_back(frame->begin() + 5, frame->end());
                }
            }
            if (so()) {
                return true;
            }
        }
        return false;
    }
    [[nodiscard]] std::size_t count(std::string_view text) const
    {
        return static_cast<std::size_t>(std::ranges::count_if(
            received, [&](const std::string& m) { return m.find(text) != std::string::npos; }));
    }
    [[nodiscard]] bool gets(PhoneLine& line, std::string_view text)
    {
        return until(line, [&] { return count(text) != 0; });
    }
    // The reply to one command.
    std::string ask(LineId id, PhoneLine& line, std::string_view op, std::string_view args = "{}")
    {
        const std::uint64_t n = next_id++;
        REQUIRE(hub->message(id, std::format(R"({{"id":{},"op":"{}","args":{}}})", n, op, args)));
        const std::string start = std::format(R"({{"id":{},)", n);
        std::string reply;
        REQUIRE(until(line, [&] {
            for (const std::string& m : received) {
                if (m.starts_with(start)) {
                    reply = m;
                }
            }
            return !reply.empty();
        }));
        return reply;
    }
    // Something done on the lane, between two of its tasks.
    void on_lane(PhoneLine& line, std::function<void(Bench&)> what)
    {
        {
            const std::lock_guard lock(probe->mutex);
            probe->todo = std::move(what);
        }
        REQUIRE(until(line, [&] {
            const std::unique_lock lock(probe->mutex, std::try_to_lock);
            return lock && !probe->todo;
        }));
    }
    // For a test that cannot let the client read. False while the lane is busy.
    [[nodiscard]] bool heard_on_lane(const std::string& text)
    {
        auto there = std::make_shared<std::atomic<int>>(0);
        std::unique_lock lock(probe->mutex);
        probe->todo = [this, there, text](Bench&) {
            *there = std::ranges::find(probe->log, text) != probe->log.end() ? 1 : 2;
        };
        probe->finished.wait_for(lock, 200ms, [&] { return *there != 0; });
        return *there == 1;
    }
    [[nodiscard]] bool heard(PhoneLine& line, const std::string& text)
    {
        for (int i = 0; i < 100; ++i) {
            bool there = false;
            on_lane(line, [&](Bench&) { there = std::ranges::find(probe->log, text) != probe->log.end(); });
            if (there) {
                return true;
            }
        }
        return false;
    }
};

[[nodiscard]] std::uint32_t vrx_in(const std::string& reply)
{
    const auto at = reply.find(R"("vrx":)");
    REQUIRE(at != std::string::npos);
    return static_cast<std::uint32_t>(std::stoul(reply.substr(at + 6)));
}

}  // namespace

TEST_CASE("A part's commands and what it tells", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));

    CHECK(rig.ask(id, line, "echo", R"({"text":""})").find("bad_args") != std::string::npos);
    CHECK(rig.ask(id, line, "echo", R"({"text":"one"})").find(R"("done":true)") != std::string::npos);
    CHECK(rig.ask(id, line, "fetch").find(R"("got":"fetched")") != std::string::npos);
    CHECK(rig.count(R"("text":"one")") == 1);

    // The same again is no news; another is told as the change it is.
    static_cast<void>(rig.ask(id, line, "echo", R"({"text":"one"})"));
    CHECK(rig.count(R"("changed":true)") == 0);
    static_cast<void>(rig.ask(id, line, "echo", R"({"text":"two"})"));
    CHECK(rig.count(R"("changed":true)") == 1);
    CHECK(rig.count(R"("text":"two")") == 0);

    // A new connection of the same client gets the whole of each.
    rig.hub->detach(id);
    rig.received.clear();
    PhoneLine again;
    const LineId next = rig.attach(0, again);
    REQUIRE(rig.gets(again, R"("text":"two")"));
    CHECK(rig.count(R"("event":"greeting")") == 1);
    CHECK(rig.heard(again, "commanded echo"));

    // Another client starts over, and the reply comes after its state.
    rig.received.clear();
    PhoneLine other;
    const LineId second = rig.attach(1, other);
    const std::string held = rig.ask(second, other, "takeOver");
    CHECK(held.find(R"("held":true)") != std::string::npos);
    CHECK(rig.count(R"("event":"greeting")") == 1);
    CHECK(rig.count(R"("event":"echo")") == 0);
    CHECK(rig.heard(other, "leaving"));
    CHECK(rig.heard(other, "reset"));
    rig.hub->detach(next);
    rig.hub->detach(second);
}

TEST_CASE("What a part wants outlives the mode and the engine", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));
    const std::uint32_t vrx =
        vrx_in(rig.ask(id, line, "addVrx", R"({"hz":100500000,"mode":"nfm"})"));

    std::uint64_t first = 0;
    rig.on_lane(line, [&](Bench& bench) {
        CHECK(bench.want_decoder("probe", vrx, "pocsag", true));
        bench.want_passband("probe", vrx, true);
        CHECK(bench.wanted_decoders("probe", vrx) == std::vector<std::string>{"pocsag"});
        CHECK(bench.wanted_decoders("other", vrx).empty());
        first = bench.receiver(vrx)->engine;
        auto& fake = *rig.clients.back();
        rpc::DecodedMessage m;
        m.text = "hello";
        fake.decoding.at({first, "pocsag"}).message(m);
        fake.passbands.at(first)({});
    });
    CHECK(rig.heard(line, std::format("decoded {} hello 0", vrx)));
    CHECK(rig.heard(line, std::format("passband {}", vrx)));

    // Another engine receiver under the same number.
    CHECK(vrx_in(rig.ask(id, line, "setMode", std::format(R"({{"vrx":{},"mode":"am"}})", vrx))) ==
          vrx);
    rig.on_lane(line, [&](Bench& bench) {
        const std::uint64_t second = bench.receiver(vrx)->engine;
        CHECK(second != first);
        auto& fake = *rig.clients.back();
        CHECK(fake.decoding.contains({second, "pocsag"}));
        CHECK(fake.passbands.contains(second));
        CHECK_FALSE(bench.vrx_of(first).has_value());
        fake.decoding.at({second, "pocsag"}).ended("no signal");
    });
    CHECK(rig.heard(line, std::format("ended {} pocsag", vrx)));
    CHECK(rig.gets(line,
                   R"("decoderError":"The decoder stopped. The gateway's log says why.")"));

    // The engine goes away and comes back with none of it.
    rig.on_lane(line, [&](Bench&) { rig.clients.back()->gone = true; });
    REQUIRE(rig.until(line, [&] { return rig.count(R"("event":"greeting")") == 2; }));
    CHECK(rig.heard(line, "stopped"));
    rig.on_lane(line, [&](Bench& bench) {
        const auto at = bench.receiver(vrx);
        REQUIRE(at.has_value());
        CHECK(rig.clients.back()->decoding.contains({at->engine, "pocsag"}));
        CHECK(rig.clients.back()->passbands.contains(at->engine));
        CHECK(bench.want_decoder("probe", vrx, "pocsag", false));
        bench.want_passband("probe", vrx, false);
        CHECK(rig.clients.back()->decoding.empty());
        CHECK(rig.clients.back()->passbands.empty());
    });

    static_cast<void>(rig.ask(id, line, "removeVrx", std::format(R"({{"vrx":{}}})", vrx)));
    CHECK(rig.heard(line, std::format("gone {} client", vrx)));
    rig.hub->detach(id);
}

TEST_CASE("Receivers a part opens, and addresses it knows", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));
    const std::uint32_t vrx = vrx_in(rig.ask(id, line, "addOne"));
    CHECK(rig.gets(line, R"("event":"vrx")"));
    rig.on_lane(line, [&](Bench& bench) {
        CHECK(bench.receiver(vrx)->receiver->hz == 100'250'000);
        const auto moved = bench.change(vrx, [](rpc::VrxParams& p) { p.squelch_dbfs = -50.0; });
        REQUIRE(moved.has_value());
        CHECK(moved->params.squelch_dbfs == -50.0);
        bench.mark(vrx, [](Receiver& r) { r.aft = true; });
    });
    CHECK(rig.gets(line, R"("aft":true)"));
    rig.on_lane(line, [&](Bench& bench) { CHECK(bench.close(vrx, "callEnded", "It was over.")); });
    CHECK(rig.gets(line, R"("cause":"callEnded")"));

    CHECK(rig.ask(id, line, "openSource", R"({"uri":"file:C:/other.cs16"})").find("refused") !=
          std::string::npos);
    CHECK(rig.ask(id, line, "openSource", R"({"uri":"file:known"})").find(R"("ok":true)") !=
          std::string::npos);
    CHECK(rig.ask(id, line, "openSource",
                  R"({"uri":"file:bare","centerHz":7100000,"sampleRate":48000,"format":"cs16"})")
              .find(R"("ok":true)") != std::string::npos);
    CHECK(rig.heard(line, "stated 7100000 48000 cs16"));
    CHECK(rig.ask(id, line, "openSource", R"({"uri":"file:bare","centerHz":null})")
              .find("refused") != std::string::npos);
    CHECK(rig.heard(line, "stated -1 -1 "));
    CHECK(rig.ask(id, line, "openSource", R"({"uri":"rtlsdr://00000001","centerHz":7100000})")
              .find("refused") != std::string::npos);

    // Detections come with the client in the background too.
    static_cast<void>(rig.ask(id, line, "foreground", R"({"on":false})"));
    rig.on_lane(line, [&](Bench&) { rig.probe->detecting = true; });
    CHECK(rig.heard(line, "detections 0"));
    rig.on_lane(line, [&](Bench& bench) {
        CHECK(bench.keep("probe:x", "7"));
        CHECK(bench.kept("probe:x") == "7");
        CHECK(bench.keep("probe:x", {}));
        CHECK_FALSE(bench.kept("probe:x").has_value());
    });
    rig.hub->detach(id);
}

namespace {

constexpr std::size_t kRowsBytes = 32 * 1024;

void picture(Bench& bench, std::size_t frames)
{
    for (std::size_t i = 0; i < frames; ++i) {
        ImageRows rows;
        rows.image = 1;
        rows.first_row = static_cast<std::uint32_t>(i);
        rows.rows = 1;
        rows.width = kRowsBytes;
        rows.px.assign(kRowsBytes, 7);
        bench.image(std::move(rows));
    }
}

}  // namespace

TEST_CASE("Pictures nobody takes hold up nothing else", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));
    PhoneLine other;
    const LineId second = rig.attach(1, other);
    REQUIRE(rig.until(other, [] { return true; }));

    {
        const std::lock_guard lock(rig.probe->mutex);
        rig.probe->todo = [](Bench& bench) { picture(bench, 200); };
    }
    REQUIRE(rig.until(line, [&] { return line.queue.image_bytes() >= 200 * kRowsBytes; }, false));

    // Its own command is run, and the reply is the next thing it is sent.
    REQUIRE(rig.hub->message(id, R"({"id":7,"op":"echo","args":{"text":"now"}})"));
    REQUIRE(rig.until(line, [&] { return rig.heard_on_lane("commanded echo"); }, false));
    SoundPacket packet;
    packet.opus.assign(100, 1);
    line.queue.sound(packet);
    CHECK((*line.queue.next())[4] == static_cast<std::uint8_t>(FrameType::Sound));
    const std::size_t waiting = line.queue.image_bytes();
    bool replied = false;
    while (!replied) {
        const auto frame = line.queue.next();
        REQUIRE(frame.has_value());
        REQUIRE((*frame)[4] == static_cast<std::uint8_t>(FrameType::Json));
        replied = std::string(frame->begin() + 5, frame->end()).starts_with(R"({"id":7,"ok":true)");
    }
    CHECK(line.queue.image_bytes() == waiting);

    // And another client is served meanwhile.
    CHECK(rig.ask(second, other, "rename", R"({"name":"Kitchen"})").find("Kitchen") !=
          std::string::npos);
    CHECK(line.queue.image_bytes() == waiting);
    CHECK(line.ended.empty());
    rig.hub->detach(second);
    rig.hub->detach(id);
}

TEST_CASE("A client that sends and never reads is closed as stalled", "[gateway][parts]")
{
    HubTiming timing;
    timing.stalled = 400ms;
    timing.linger = 200ms;
    Rig rig(timing);
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));

    // One that has nothing to take is not stalled, however long that lasts.
    const auto quiet = std::chrono::steady_clock::now() + 600ms;
    REQUIRE(rig.until(line, [&] { return std::chrono::steady_clock::now() > quiet; }));
    CHECK(line.ended.empty());

    {
        const std::lock_guard lock(rig.probe->mutex);
        rig.probe->todo = [](Bench& bench) { picture(bench, 200); };
    }
    REQUIRE(rig.until(line, [&] {
        rig.hub->heard(id);
        return !line.ended.empty();
    }, false));
    CHECK(line.ended == "stalled");

    // Nobody comes back, so the radio and what the parts hold are given up,
    // without waiting for the next client.
    const int before = rig.probe->resets;
    PhoneLine nobody;
    CHECK(rig.until(nobody, [&] { return rig.probe->resets > before; }));
    PhoneLine again;
    static_cast<void>(rig.attach(0, again));
    CHECK(rig.gets(again, R"("event":"greeting")"));
    CHECK(again.queue.image_bytes() == 0);
}

TEST_CASE("A client's settings are its own and the desktop's stay", "[gateway][settings]")
{
    const std::map<std::string, std::string> stored = {{"display/oledBlack", "true"},
                                                       {"display/showAudioStrip", "false"},
                                                       {"display/floorPinned", "true"},
                                                       {"display/floorDb", "-110"},
                                                       {"engine/highRateAudio", "true"}};
    Rig rig({}, stored);
    rig.running_high_rate = false;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    const auto shown = [&](std::string_view name, std::string_view value, std::string_view source) {
        return rig.count(std::format(R"({{"name":"{}","value":{},"source":"{}","scope":"all",)"
                                     R"("settable":true)",
                                     name, value, source)) != 0;
    };
    REQUIRE(rig.gets(line, R"("event":"settings")"));
    CHECK(shown("oledBlack", "true", "desktop"));
    CHECK(shown("showAudioStrip", "false", "desktop"));
    CHECK(shown("floorDb", "-110", "desktop"));
    CHECK(shown("spectrumFloorSmoothing", "true", "desktop"));
    CHECK(shown("highRateAudio", R"(true)", "desktop"));
    // The engine that runs was started otherwise. Nothing restarts it for that.
    CHECK(rig.count(R"("name":"highRateAudio","value":true,"source":"desktop","scope":"all",)"
                    R"("settable":true,"needsRestart":true)") == 1);
    CHECK_FALSE(rig.own_high_rate.has_value());

    rig.received.clear();
    const std::string off =
        rig.ask(id, line, "setSetting", R"({"name":"highRateAudio","value":false})");
    CHECK(off.find(R"("value":false,"source":"client","needsRestart":false)") != std::string::npos);
    CHECK(rig.own_high_rate == false);
    CHECK(rig.clients.size() == 1);
    REQUIRE(rig.gets(line, R"("event":"settings")"));

    // One end of the scale moved: the event has all four as the client's.
    rig.received.clear();
    CHECK(rig.ask(id, line, "setSetting", R"({"name":"floorDb","value":-95.5})")
              .find(R"("value":-95.5,"source":"client","needsRestart":false)") !=
          std::string::npos);
    REQUIRE(rig.gets(line, R"("event":"settings")"));
    CHECK(shown("floorDb", "-95.5", "client"));
    CHECK(shown("floorPinned", "true", "client"));
    CHECK(shown("ceilingPinned", "false", "client"));
    CHECK(shown("oledBlack", "true", "desktop"));

    CHECK(rig.ask(id, line, "setSetting", R"({"name":"oledBlack","value":1})")
              .find("bad_args") != std::string::npos);
    CHECK(rig.ask(id, line, "setSetting", R"({"name":"lastSource","value":"x"})")
              .find("refused") != std::string::npos);
    CHECK(rig.desktop == stored);

    // Kept for this client, and nobody else's.
    CHECK(rig.devices->find(rig.paired[0].id)->settings.at("floorDb") == "-95.5");
    CHECK(rig.devices->find(rig.paired[1].id)->settings.empty());
    PhoneLine other;
    const LineId second = rig.attach(1, other);
    rig.received.clear();
    static_cast<void>(rig.ask(second, other, "takeOver"));
    CHECK(shown("floorDb", "-110", "desktop"));
    CHECK_FALSE(rig.own_high_rate.has_value());
    rig.hub->detach(second);
    rig.hub->detach(id);
}

TEST_CASE("A signal in the half channel below the band is told at its frequency",
          "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));
    rig.on_lane(line, [&](Bench&) {
        rpc::Detection d;
        d.id = 7;
        d.center_hz = 98'790'000;  // 10 kHz below 100 MHz less half of 2.4 MHz
        d.confidence = d.margin_confidence = 0.9;
        rig.clients.back()->detection_list.detections = {d};
        rig.clients.back()->detection_list.decisions = 1;
        rig.probe->detecting = true;
    });
    CHECK(rig.gets(line, R"("centerHz":101190000)"));
    CHECK(rig.heard(line, "detection at 101190000"));
    rig.hub->detach(id);
}

TEST_CASE("The passband, the front end and the counters say what the engine said",
          "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"greeting")"));

    rig.on_lane(line, [&](Bench&) {
        auto& engine = *rig.clients.back();
        engine.stats.front_end = rpc::FrontEndState::FloorFollowsSignal;
        engine.stats.front_end_slope = 0.75;
        engine.stats.front_end_floor_lift_db = 6.5;
        engine.engine_info.device.name = "Example GPU";
        engine.engine_info.device.vendor = "Example";
    });
    CHECK(rig.gets(line, R"("frontEnd":{"state":"floor-follows-signal","slope":0.75,)"
                         R"("floorLiftDb":6.5})"));
    CHECK(rig.until(line, [&] {
        return rig.ask(id, line, "engineInfo").find(R"("vendor":"Example")") != std::string::npos;
    }));
    CHECK(rig.ask(id, line, "engineInfo").find(R"("startable":true)") != std::string::npos);

    const std::uint32_t vrx =
        vrx_in(rig.ask(id, line, "addVrx", R"({"hz":100100000,"mode":"nfm"})"));
    const auto send_passband = [&] {
        rig.on_lane(line, [&](Bench&) {
            rpc::PassbandFrame f;
            f.geometry.bins = 4;
            f.geometry.bin_width = {.numerator = 100, .denominator = 1};
            f.power_db = {-90.0F, -80.0F, -70.0F, -90.0F};
            f.notch_marks = {{1200.0, 100.0, 40.0, 0}};
            f.carriers = {{-850.0, 30.0, -61.5F, 2.5F}};
            rpc::SymbolScope s;
            s.kind = rpc::SymbolKind::Levels;
            s.symbol_rate_hz = 4800.0;
            s.points = {1.0F, -1.0F};
            s.ideal = {-1.0F, 1.0F};
            s.eye_trace_length = 2;
            s.eye = {0.5F, -0.5F};
            f.symbols = s;
            for (const auto& [engine_vrx, callback] : rig.clients.back()->passbands) {
                callback(f);
            }
        });
    };
    const std::string which = std::format(R"({{"vrx":{},"on":true)", vrx);
    static_cast<void>(rig.ask(id, line, "passband", which + "}"));
    rig.received.clear();
    send_passband();
    REQUIRE(rig.gets(line, R"("event":"passbandInfo")"));
    CHECK(rig.count(R"("notches":[{"offsetHz":1200,"widthHz":100,"depthDb":40}])") == 1);
    CHECK(rig.count(R"("carriers":[{"offsetHz":-850,"widthHz":30,"levelDb":-61.5,)"
                    R"("ageSeconds":2.5}])") == 1);
    CHECK(rig.count(R"("symbols":)") == 0);

    static_cast<void>(rig.ask(id, line, "passband", which + R"(,"symbols":true})"));
    CHECK(rig.until(line, [&] {
        send_passband();
        return rig.count(R"("symbols":{"kind":"levels")") != 0;
    }));
    CHECK(rig.count(R"("eye":{"traceLength":2,"values":[0.5,-0.5]})") != 0);

    CHECK(rig.ask(id, line, "streamStats").find("skippedMs") == std::string::npos);
    static_cast<void>(rig.ask(id, line, "audio", which + "}"));
    std::string counted;
    CHECK(rig.until(line, [&] {
        counted = rig.ask(id, line, "streamStats");
        return counted.find(std::format(R"("audio":[{{"vrx":{},)", vrx)) != std::string::npos;
    }));
    for (const char* field : {R"("bufferMs":500)", R"("skippedMs":0)", R"("overranMs":0)",
                              R"("missingMs":0)", R"("gaps":0)",R"("audio":[)", R"("decoders":[)", R"("lateFrames":)",
                              R"("realigned":)", R"("sent":)", R"("replaced":)"}) {
        INFO(counted << " lacks " << field);
        CHECK(counted.find(field) != std::string::npos);
    }
    rig.hub->detach(id);
}

TEST_CASE("Spectrum frames the engine left out are counted", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"sourceStats")"));
    CHECK(rig.count("spectrumFramesDropped") == 0);

    static_cast<void>(rig.ask(
        id, line, "setView",
        R"({"view":"main","centerHz":100000000,"spanHz":1000000,"widthPx":100})"));
    CHECK(rig.gets(line, R"("spectrumFramesDropped":0,)"));

    rig.on_lane(line, [&](Bench&) {
        auto& engine = *rig.clients.back();
        const std::uint64_t nth = engine.spectrum_nth;
        rpc::SpectrumFrame f;
        f.power_db.assign(100, -90.0F);
        f.geometry.bins = 100;
        f.geometry.bin_width = {.numerator = 24'000, .denominator = 1};
        f.geometry.bin_zero = {.numerator = -1'200'000, .denominator = 1};
        // The first is no gap, however late it is. Then one, and two, are missing.
        for (const std::uint64_t step : {10, 11, 13, 16}) {
            f.sequence = step * nth;
            f.start = f.sequence * 1000;
            engine.spectrum(f);
        }
        // Another stream's numbers say nothing about this one's.
        f.timeshift_replay = true;
        f.sequence = 900 * nth;
        engine.spectrum(f);
    });
    CHECK(rig.gets(line, R"("spectrumFramesDropped":3,)"));
    rig.hub->detach(id);
}

TEST_CASE("Only the client with the radio clears the bursts", "[gateway][parts]")
{
    Rig rig;
    PhoneLine line;
    const LineId id = rig.attach(0, line);
    REQUIRE(rig.gets(line, R"("event":"bursts")"));
    PhoneLine other;
    const LineId second = rig.attach(1, other);

    CHECK(rig.ask(second, other, "clearBursts").find("no_lease") != std::string::npos);
    // Of a list that is empty already there is the reply and no event.
    const auto told = rig.count(R"("event":"bursts")");
    CHECK(rig.ask(id, line, "clearBursts").find(R"("ok":true)") != std::string::npos);
    CHECK(rig.count(R"("event":"bursts")") == told);

    // Whoever has the radio next is told the list as it is then.
    rig.received.clear();
    static_cast<void>(rig.ask(second, other, "takeOver"));
    CHECK(rig.gets(other, R"("event":"bursts","whole":true)"));
    CHECK(rig.ask(id, line, "clearBursts").find("no_lease") != std::string::npos);
    rig.hub->detach(second);
    rig.hub->detach(id);
}
