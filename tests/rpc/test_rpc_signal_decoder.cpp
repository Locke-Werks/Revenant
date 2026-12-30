// A signal decoder plugin on a live engine: turned on over the wire, fed by the
// wideband tap, and heard through subscribeAudio.
//
// The plugins are real DLLs, tests/plugin/signal_decoder_test_plugin.cpp built
// once per defect. The good one locks on any power, plays a tone per program
// (1000 Hz on program 1, 2000 Hz on program 2), and puts what it was told of
// gaps and retunes in its status line, which is how the cases read back what
// the host did. It also fails for good if the host breaks a rule of the ABI,
// so every case where it keeps running is a check of those too.

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/decode/signal_decoder_plugin.h"
#include "core/rpc/client.h"
#include "core/rpc/types.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"
#include "tests/rpc/rpc_fixture.h"
#include "tests/support/temp_path.h"

#include "signal_decoder_test_plugin_paths.h"

using namespace revenant;
using test::Harness;
using test::HarnessOptions;

namespace {

constexpr std::int64_t kReceiverCenter = 131'072;

// Never reached: each case stops the engine when it has seen enough.
constexpr dsp::SampleIndex kRunSamples = 60 * static_cast<dsp::SampleIndex>(test::kSourceRate);

[[nodiscard]] decode::SignalDecoderSet plugins(std::string_view name,
                                               std::initializer_list<const char*> dlls) {
    std::error_code ec;
    const std::filesystem::path dir =
        test::unique_temp_path(std::format("revenant_rpc_signal_decoder-{}", name));
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    for (const char* dll : dlls) {
        const std::filesystem::path source(dll);
        std::filesystem::copy_file(source, dir / source.filename(),
                                   std::filesystem::copy_options::overwrite_existing, ec);
        INFO(dll);
        REQUIRE_FALSE(ec);
    }
    decode::SignalDecoderScanOptions options;
    options.directory = dir;
    return decode::scan_signal_decoders(options);
}

// Noise alone, loud enough in any part of the band for the fixture to call it
// a signal, which the scene the other cases share is not.
[[nodiscard]] HarnessOptions running_options(const decode::SignalDecoderSet& set,
                                             std::int64_t center_hz = 0) {
    HarnessOptions options;
    options.source_uri =
        std::format("synthetic:wideband?rate={}&emitters=0&noise_dbfs=-15&samples={}&center={}",
                    test::kSourceRate, kRunSamples, center_hz);
    options.pace = 1.0;
    options.signal_decoders = &set;
    return options;
}

[[nodiscard]] rpc::VrxParams receiver(std::int64_t center = kReceiverCenter,
                                      rpc::Demod demod = rpc::Demod::Nfm) {
    rpc::VrxParams params;
    params.center = center;
    params.bandwidth = 12'000;
    params.demod = demod;
    return params;
}

void bring_up(Harness& harness, const HarnessOptions& options) {
    const auto ready = harness.open(options);
    INFO(test::message_of(ready));
    REQUIRE(ready.has_value());
    const auto started = harness.start_engine();
    INFO(test::message_of(started));
    REQUIRE(started.has_value());
}

[[nodiscard]] std::uint64_t add(Harness& harness, const rpc::VrxParams& params) {
    const auto vrx = harness.client().add_vrx(params);
    INFO(test::message_of(vrx));
    REQUIRE(vrx.has_value());
    return *vrx;
}

// Polls until `done`, and answers with the last status either way.
[[nodiscard]] rpc::SignalDecoderStatus wait_for(
    rpc::Client& client, std::uint64_t vrx,
    const std::function<bool(const rpc::SignalDecoderStatus&)>& done, int timeout_ms = 15'000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto status = client.signal_decoder_status(vrx);
        INFO(test::message_of(status));
        REQUIRE(status.has_value());
        if (done(*status) || std::chrono::steady_clock::now() >= deadline) {
            return *status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

[[nodiscard]] bool says(const rpc::SignalDecoderStatus& status, std::string_view text) {
    return status.note.find(text) != std::string::npos;
}

// What a listener heard: the first channel, and whether the stream was whole.
class Listener {
public:
    void take(const rpc::AudioChunk& chunk) {
        const std::scoped_lock held(lock_);
        if (chunks_++ == 0) {
            rate_ = chunk.sample_rate;
            channels_ = chunk.channel_count;
        } else if (chunk.sample_rate != rate_ || chunk.channel_count != channels_ ||
                   chunk.sample_index != next_) {
            ++breaks_;
        }
        next_ = chunk.sample_index + chunk.frames();
        for (std::size_t i = 0; i < chunk.samples.size(); i += chunk.channel_count) {
            heard_.push_back(chunk.samples[i]);
        }
    }

    [[nodiscard]] std::size_t frames() const {
        const std::scoped_lock held(lock_);
        return heard_.size();
    }
    [[nodiscard]] std::uint32_t rate() const {
        const std::scoped_lock held(lock_);
        return rate_;
    }
    [[nodiscard]] std::uint64_t breaks() const {
        const std::scoped_lock held(lock_);
        return breaks_;
    }

    // How much of the last quarter second's power is one tone, 0 to 1.
    [[nodiscard]] double share(double hz) const {
        const std::scoped_lock held(lock_);
        const std::size_t count = std::min<std::size_t>(heard_.size(), rate_ / 4);
        double re = 0.0;
        double im = 0.0;
        double all = 0.0;
        for (std::size_t i = heard_.size() - count; i < heard_.size(); ++i) {
            const double x = heard_[i];
            const double at = 2.0 * std::numbers::pi * hz * static_cast<double>(i) / rate_;
            re += x * std::cos(at);
            im += x * std::sin(at);
            all += x * x;
        }
        return all <= 0.0 ? 0.0 : 2.0 * (re * re + im * im) / (static_cast<double>(count) * all);
    }

    [[nodiscard]] bool wait_for_tone(double hz, int timeout_ms = 10'000) const {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (share(hz) > 0.95) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return false;
    }

private:
    mutable std::mutex lock_;
    std::vector<float> heard_;
    std::uint32_t rate_ = 0;
    std::uint16_t channels_ = 0;
    std::uint64_t next_ = 0;
    std::uint64_t chunks_ = 0;
    std::uint64_t breaks_ = 0;
};

[[nodiscard]] std::shared_ptr<Listener> listen(rpc::Client& client, std::uint64_t vrx) {
    auto listener = std::make_shared<Listener>();
    const auto subscribed = client.subscribe_audio(
        vrx, 500, [listener](const rpc::AudioChunk& chunk) { listener->take(chunk); }, {});
    INFO(test::message_of(subscribed));
    REQUIRE(subscribed.has_value());
    return listener;
}

}  // namespace

TEST_CASE("signal decoder plugins cross the wire, scanned or not", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    {
        Harness harness;
        REQUIRE(harness.open(HarnessOptions{}).has_value());
        const auto none = harness.client().signal_decoders();
        REQUIRE(none.has_value());
        CHECK_FALSE(none->scanned);
        CHECK(none->files.empty());

        const std::uint64_t vrx = add(harness, receiver());
        const auto on = harness.client().set_signal_decoder(vrx, true, "");
        REQUIRE_FALSE(on.has_value());
        CHECK(on.error().message.find("no signal decoder plugin") != std::string::npos);
    }

    const auto set = plugins("listing", {kTestSignalDecoderGood, kTestSignalDecoderOldAbi});
    HarnessOptions options;
    options.signal_decoders = &set;
    Harness harness;
    REQUIRE(harness.open(options).has_value());
    const auto listed = harness.client().signal_decoders();
    REQUIRE(listed.has_value());
    CHECK(listed->scanned);
    CHECK(listed->directory_present);
    CHECK(listed->status == set.status_line());
    REQUIRE(listed->files.size() == 2);
    const bool first = listed->files[0].loaded;
    const rpc::SignalDecoderFile& good = listed->files[first ? 0 : 1];
    const rpc::SignalDecoderFile& old = listed->files[first ? 1 : 0];
    CHECK(good.loaded);
    CHECK(good.name == "test-signal");
    CHECK(good.modes == std::vector<std::string>{"wfm", "nfm"});
    CHECK(good.bandwidth_hz == 200'000.0);
    CHECK_FALSE(old.loaded);
    CHECK_FALSE(old.detail.empty());
}

TEST_CASE("a signal decoder plugin's audio is heard as the receiver's", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    const auto set = plugins("heard", {kTestSignalDecoderGood});
    Harness harness;
    bring_up(harness, running_options(set));
    rpc::Client& client = harness.client();
    const std::uint64_t vrx = add(harness, receiver());
    const auto listener = listen(client, vrx);

    const auto on = client.set_signal_decoder(vrx, true, "");
    INFO(test::message_of(on));
    REQUIRE(on.has_value());
    CHECK(on->on);
    CHECK(on->plugin == "test-signal");
    CHECK_FALSE(on->audible);

    const auto playing =
        wait_for(client, vrx, [](const rpc::SignalDecoderStatus& s) { return s.audible; });
    INFO("note: " << playing.note << " fault: " << playing.fault);
    REQUIRE(playing.audible);
    CHECK(playing.locked);
    CHECK(playing.station == "Test Station");
    CHECK(playing.title == "Title 1");
    CHECK(playing.artist == "Test Artist");
    CHECK(playing.program == 1U);
    REQUIRE(playing.programs.size() == 3);
    CHECK(playing.programs[1].name == "Test Two");
    CHECK(playing.sample_rate >= 240'000.0);
    CHECK(playing.sample_rate <= 1'000'000.0);
    CHECK(says(playing, "gaps 0 retunes 0"));
    CHECK(listener->wait_for_tone(1'000.0));

    // Turning it on again changes nothing.
    const auto again = client.set_signal_decoder(vrx, true, "test-signal");
    REQUIRE(again.has_value());
    CHECK(again->locked);

    REQUIRE(client.select_signal_program(vrx, 2).has_value());
    CHECK(listener->wait_for_tone(2'000.0));
    const auto second = wait_for(client, vrx, [](const rpc::SignalDecoderStatus& s) {
        return s.program == 2U && s.title == "Title 2";
    });
    CHECK(second.program == 2U);
    CHECK(second.title == "Title 2");

    const auto unknown = client.select_signal_program(vrx, 5);
    REQUIRE_FALSE(unknown.has_value());
    CHECK(unknown.error().message.find("no program 5") != std::string::npos);

    // Off: the receiver's own audio is back, on a stream that never broke.
    const auto off = client.set_signal_decoder(vrx, false, "");
    REQUIRE(off.has_value());
    CHECK_FALSE(off->on);
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    CHECK(listener->share(2'000.0) < 0.5);
    CHECK(listener->breaks() == 0);

    // And on once more, through a new instance of the plugin.
    REQUIRE(client.set_signal_decoder(vrx, true, "").has_value());
    CHECK(listener->wait_for_tone(1'000.0));

    // The receiver goes with its decoder running.
    REQUIRE(client.remove_vrx(vrx).has_value());
    CHECK_FALSE(client.signal_decoder_status(vrx).has_value());
}

TEST_CASE("a slow signal decoder plugin holds up neither the engine nor the audio",
          "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    const auto set = plugins("slow", {kTestSignalDecoderSlow});
    Harness harness;
    bring_up(harness, running_options(set));
    rpc::Client& client = harness.client();
    const std::uint64_t vrx = add(harness, receiver());
    const auto listener = listen(client, vrx);
    REQUIRE(client.set_signal_decoder(vrx, true, "").has_value());

    const auto behind = wait_for(client, vrx, [](const rpc::SignalDecoderStatus& s) {
        return s.blocks_dropped > 50 && s.note.find("gaps 0") == std::string::npos &&
               !s.note.empty();
    });
    INFO("note: " << behind.note << " fault: " << behind.fault);
    CHECK(behind.on);
    CHECK(behind.blocks_dropped > 50);

    // The plugin was told of what it lost, in a count it could follow.
    CHECK_FALSE(says(behind, "gaps 0"));

    // Three seconds of audio in three seconds, in one piece.
    const std::size_t before = listener->frames();
    std::this_thread::sleep_for(std::chrono::seconds(3));
    const double seconds =
        static_cast<double>(listener->frames() - before) / static_cast<double>(listener->rate());
    CHECK(seconds > 2.5);
    CHECK(listener->breaks() == 0);

    // Nor does it hold up a client that is done with it.
    const auto start = std::chrono::steady_clock::now();
    REQUIRE(client.set_signal_decoder(vrx, false, "").has_value());
    REQUIRE(client.remove_vrx(vrx).has_value());
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(1'500));
}

TEST_CASE("a signal decoder plugin follows its receiver's tuning", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    constexpr std::int64_t kCenter = 100'000'000;
    const auto set = plugins("retune", {kTestSignalDecoderGood});
    Harness harness;
    HarnessOptions options = running_options(set, kCenter);
    options.movable_centre = true;
    bring_up(harness, options);
    rpc::Client& client = harness.client();
    const std::uint64_t vrx = add(harness, receiver());
    REQUIRE(client.set_signal_decoder(vrx, true, "").has_value());

    const auto at = [](std::int64_t hz, int retunes) {
        return [text = std::format("retunes {} ", retunes),
                center = std::format("center {}", hz)](const rpc::SignalDecoderStatus& s) {
            // Locked, so the plugin has had blocks: a move before its first
            // block is no retune to it.
            return s.locked && says(s, text) && says(s, center);
        };
    };
    const auto first = at(kCenter + kReceiverCenter, 0);
    auto status = wait_for(client, vrx, first);
    INFO("note: " << status.note << " fault: " << status.fault);
    REQUIRE(first(status));

    // The squelch alone is not a move.
    rpc::VrxParams quieter = receiver();
    quieter.squelch_dbfs = -120.0;
    const auto set_squelch = client.set_vrx_params(vrx, quieter);
    INFO(test::message_of(set_squelch));
    REQUIRE(set_squelch.has_value());

    REQUIRE(client.set_vrx_params(vrx, receiver(kReceiverCenter + 50'000)).has_value());
    const auto moved = at(kCenter + kReceiverCenter + 50'000, 1);
    status = wait_for(client, vrx, moved);
    INFO("after the receiver moved: " << status.note << status.fault);
    CHECK(moved(status));

    // To where part of what the plugin needs is off the edge of the source.
    // It waits there, says so, and goes on when the receiver comes back.
    REQUIRE(client.set_vrx_params(vrx, receiver(1'150'000)).has_value());
    status = wait_for(client, vrx,
                      [](const rpc::SignalDecoderStatus& s) { return says(s, "tune the radio"); });
    INFO("at the edge: " << status.note << status.fault);
    CHECK(status.on);
    CHECK_FALSE(status.locked);
    CHECK(says(status, "tune the radio"));

    REQUIRE(client.set_vrx_params(vrx, receiver()).has_value());
    // Once or twice here too: a chunk cut before the receiver came back may
    // still arrive after it, and then both that one and the next are a move.
    const auto back_once = at(kCenter + kReceiverCenter, 2);
    const auto back_twice = at(kCenter + kReceiverCenter, 3);
    const auto back = [&](const rpc::SignalDecoderStatus& s) {
        return back_once(s) || back_twice(s);
    };
    status = wait_for(client, vrx, back);
    INFO("back again: " << status.note << status.fault);
    CHECK(back(status));

    // The front end under it. The receiver stays on its station, so the centre
    // comes out the same, and the plugin is told that the signal was broken.
    // Once or twice: the source and the receiver on it move one after the
    // other.
    const int retunes = back_twice(status) ? 3 : 2;
    const auto centre = client.set_source_center(kCenter + 1'000'000);
    INFO(test::message_of(centre));
    REQUIRE(centre.has_value());
    const auto source_moved = [once = at(kCenter + kReceiverCenter, retunes + 1),
                               twice = at(kCenter + kReceiverCenter, retunes + 2)](
                                  const rpc::SignalDecoderStatus& s) {
        return once(s) || twice(s);
    };
    status = wait_for(client, vrx, source_moved);
    INFO("after the source moved: " << status.note << status.fault);
    CHECK(source_moved(status));
    CHECK(status.fault.empty());
}

TEST_CASE("a signal decoder plugin is refused where it cannot run", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    const auto set = plugins("refused", {kTestSignalDecoderGood});
    Harness harness;
    bring_up(harness, running_options(set));
    rpc::Client& client = harness.client();

    const auto refusal = [&client](std::uint64_t vrx, const std::string& name) {
        const auto on = client.set_signal_decoder(vrx, true, name);
        REQUIRE_FALSE(on.has_value());
        const auto status = client.signal_decoder_status(vrx);
        REQUIRE(status.has_value());
        CHECK_FALSE(status->on);
        return on.error().message;
    };

    const std::uint64_t vrx = add(harness, receiver());
    CHECK(refusal(vrx, "nobody").find("nobody") != std::string::npos);

    // A mode it does not serve.
    const std::uint64_t am = add(harness, receiver(kReceiverCenter, rpc::Demod::Am));
    CHECK(refusal(am, "").find("am") != std::string::npos);

    // Too close to the edge of what the radio receives.
    const std::uint64_t edge = add(harness, receiver(1'150'000));
    CHECK(refusal(edge, "").find("200 kHz") != std::string::npos);

    CHECK_FALSE(client.set_signal_decoder(9'999, true, "").has_value());
    CHECK_FALSE(client.signal_decoder_status(9'999).has_value());
    CHECK_FALSE(client.select_signal_program(vrx, 1).has_value());

    // A receiver that never had one answers, with nothing on.
    const auto idle = client.signal_decoder_status(vrx);
    REQUIRE(idle.has_value());
    CHECK(*idle == rpc::SignalDecoderStatus{});
}

TEST_CASE("a signal decoder plugin that needs a faster radio says so", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    const auto set = plugins("toofast", {kTestSignalDecoderTooFast});
    HarnessOptions options;
    options.signal_decoders = &set;
    Harness harness;
    REQUIRE(harness.open(options).has_value());
    const std::uint64_t vrx = add(harness, receiver());
    const auto on = harness.client().set_signal_decoder(vrx, true, "");
    REQUIRE_FALSE(on.has_value());
    INFO(on.error().message);
    CHECK(on.error().message.find("test-signal") != std::string::npos);
}

TEST_CASE("a signal decoder plugin that ends by itself leaves its reason and the audio",
          "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    for (const char* dll : {kTestSignalDecoderFails, kTestSignalDecoderRefuse}) {
        INFO(dll);
        const auto set = plugins("ends", {dll});
        Harness harness;
        bring_up(harness, running_options(set));
        rpc::Client& client = harness.client();
        const std::uint64_t vrx = add(harness, receiver());
        const auto listener = listen(client, vrx);
        REQUIRE(client.set_signal_decoder(vrx, true, "").has_value());

        const auto ended = [](const rpc::SignalDecoderStatus& s) { return !s.fault.empty(); };
        auto status = wait_for(client, vrx, ended);
        CHECK_FALSE(status.on);
        CHECK_FALSE(status.audible);
        CHECK(status.plugin == "test-signal");
        CHECK_FALSE(status.fault.empty());

        const std::size_t before = listener->frames();
        std::this_thread::sleep_for(std::chrono::seconds(1));
        CHECK(listener->frames() > before);
        CHECK(listener->breaks() == 0);

        // Turned on again it is tried again, and off clears the reason.
        const auto retried = client.set_signal_decoder(vrx, true, "");
        REQUIRE(retried.has_value());
        status = wait_for(client, vrx, ended);
        CHECK_FALSE(status.fault.empty());
        REQUIRE(client.set_signal_decoder(vrx, false, "").has_value());
        status = wait_for(client, vrx, [](const rpc::SignalDecoderStatus&) { return true; });
        CHECK(status.fault.empty());
    }
}

TEST_CASE("closing the source ends a signal decoder plugin", "[gpu][rpc][plugin]") {
    REVENANT_NEEDS_GPU();
    const auto set = plugins("closed", {kTestSignalDecoderGood});
    Harness harness;
    bring_up(harness, running_options(set));
    rpc::Client& client = harness.client();
    const std::uint64_t vrx = add(harness, receiver());
    const auto listener = listen(client, vrx);
    REQUIRE(client.set_signal_decoder(vrx, true, "").has_value());
    const auto playing =
        wait_for(client, vrx, [](const rpc::SignalDecoderStatus& s) { return s.audible; });
    REQUIRE(playing.audible);
    const auto closed = client.close_source();
    INFO(test::message_of(closed));
    REQUIRE(closed.has_value());
    CHECK_FALSE(client.signal_decoder_status(vrx).has_value());
}
