// The engine's own reading of a signal in the band's top half channel.
//
// The spectrum frame begins half a coarse channel below the band, and those
// first bins hold the band's top (core/dsp/band_order.h). Clients put that
// right for what they draw. These cases are about what the engine does with
// the same signals before a client is involved: whether it names them, and
// the frequency it writes into a capture and into the offline index.
//
// THE SCENE is two pairs. An idling DMR repeater and a bare carrier in mid
// band, and the same two samples for sample in the top half channel, 75 kHz
// wide on this grid. The mid band pair is the control, and what makes it one is
// that each signal has the same place in its coarse channel as its twin at the
// top: the carriers 50 kHz below their channel's centre, the DMR 20 kHz below.
// A name can depend on that place. With it equal, a name or a frequency that is
// right in mid band and wrong at the top is the band order and neither the
// classifier nor the level.
//
// Its own file because it links tools/siggen's scene library, as
// test_rpc_detect_voice.cpp does.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "core/capture/format.h"
#include "core/capture/index.h"
#include "core/decode/dmr.h"
#include "core/dsp/synth/dmr_mod.h"
#include "core/dsp/types.h"
#include "core/engine/engine.h"
#include "core/error.h"
#include "core/rpc/band_order.h"
#include "core/rpc/client.h"
#include "core/rpc/server.h"
#include "core/rpc/types.h"
#include "tests/capture/catalog_fixture.h"
#include "tests/reference/gpu_fixture.h"
#include "tests/reference/reference_diff.h"
#include "tests/rpc/rpc_fixture.h"
#include "tests/support/temp_path.h"
#include "tools/siggen/lift.h"
#include "ui/models/dv_spawn.h"

using namespace revenant;

namespace {

constexpr dsp::SampleRate kRate = 2'400'000;
constexpr dsp::SampleRate kEmitterRate = 48'000;
constexpr std::uint32_t kGrid = 16;
constexpr dsp::Hertz kCentre = 146'000'000;
constexpr dsp::Hertz kHalfChannel = kRate / kGrid / 2;

struct Placed {
    const char* name;
    dsp::Hertz offset;
};

constexpr Placed kMidDmr{"DMR in mid band", 430'000};
constexpr Placed kMidCarrier{"carrier in mid band", 250'000};
constexpr Placed kTopDmr{"DMR in the top half channel", 1'180'000};
constexpr Placed kTopCarrier{"carrier in the top half channel", 1'150'000};
constexpr std::array kAll = {kMidDmr, kMidCarrier, kTopDmr, kTopCarrier};

static_assert(kTopDmr.offset > kRate / 2 - kHalfChannel);
static_assert(kTopCarrier.offset > kRate / 2 - kHalfChannel);

// Well under the 30 kHz between the nearest two emitters.
constexpr dsp::Hertz kNear = 8'000;

[[nodiscard]] bool near(const Placed& emitter, dsp::Hertz absolute) {
    return std::abs(absolute - (kCentre + emitter.offset)) <= kNear;
}

struct SceneFile {
    std::filesystem::path path = test::unique_temp_path("revenant-top-channel", ".cf32");

    SceneFile() = default;
    SceneFile(const SceneFile&) = delete;
    SceneFile& operator=(const SceneFile&) = delete;
    ~SceneFile() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
};

void write_scene(const SceneFile& file, double seconds) {
    // tools/siggen/labelled.cpp's DMR emitter: every slot an idle burst.
    std::vector<siggen::DmrSlot> slots;
    const std::array<std::uint8_t, decode::kDmrCachPayloadBits> payload{};
    for (std::size_t i = 0; i < 144; ++i) {
        siggen::DmrSlot slot;
        slot.cach = siggen::dmr_cach(false, i % 2 == 0 ? 1 : 2, 0, payload);
        slot.burst = siggen::dmr_idle_burst(decode::DmrSyncType::BsData, 1);
        slots.push_back(slot);
    }
    siggen::DmrModConfig mod;
    mod.rate = kEmitterRate;
    const auto dmr = siggen::dmr_render_slots(mod, slots);
    INFO(test::message_of(dmr));
    REQUIRE(dmr.has_value());
    const std::vector<dsp::Complex32> carrier(static_cast<std::size_t>(kEmitterRate),
                                              dsp::Complex32(1.0F, 0.0F));

    std::vector<siggen_lift::LiftedEmitter> emitters;
    emitters.push_back({kMidDmr.name, kMidDmr.offset, kEmitterRate, *dmr, 30.0});
    emitters.push_back({kMidCarrier.name, kMidCarrier.offset, kEmitterRate, carrier, 30.0});
    emitters.push_back({kTopDmr.name, kTopDmr.offset, kEmitterRate, *dmr, 30.0});
    emitters.push_back({kTopCarrier.name, kTopCarrier.offset, kEmitterRate, carrier, 30.0});

    siggen_lift::LiftSpec lift;
    lift.rate = kRate;
    lift.total_samples = static_cast<std::uint64_t>(seconds * static_cast<double>(kRate));
    lift.seed = 1444;
    std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.good());
    const auto wrote = siggen_lift::render_lifted(
        emitters, lift, [&](std::span<const std::complex<float>> block) -> Status {
            out.write(reinterpret_cast<const char*>(block.data()),
                      static_cast<std::streamsize>(block.size_bytes()));
            return out.good() ? Status{} : fail("writing the scene failed");
        });
    INFO(test::message_of(wrote));
    REQUIRE(wrote.has_value());
}

// The frequency of every annotation, for a failure to show.
template <typename Rows, typename Centre>
[[nodiscard]] std::string offsets_of(const Rows& rows, Centre centre) {
    std::string out;
    for (const auto& row : rows) {
        out += std::format("{:+} Hz '{}'; ", centre(row) - kCentre, row.family);
    }
    return out;
}

// What both kinds of annotation owe the scene: every emitter at its own
// frequency, and nothing outside the band that was sampled.
template <typename Rows, typename Centre>
void check_places(const Rows& rows, Centre centre) {
    INFO("annotations: " << offsets_of(rows, centre));
    for (const Placed& emitter : kAll) {
        INFO(emitter.name << " at " << emitter.offset << " Hz from the centre");
        CHECK(std::ranges::any_of(rows,
                                  [&](const auto& row) { return near(emitter, centre(row)); }));
    }
    CHECK(std::ranges::none_of(
        rows, [&](const auto& row) { return centre(row) < kCentre - kRate / 2; }));
}

}  // namespace

// REJECTS: a tier two that asks for its probe where the unturned frame puts
// the signal, which is outside the band and refused, so the signal never gets
// a name and automatic digital voice never opens a receiver on it. And live
// annotations written at that same frequency.
TEST_CASE("the engine names and files a signal in the top half channel where it is",
          "[gpu][rpc][detect][capture][top_channel]") {
    REVENANT_NEEDS_GPU();

    const SceneFile scene;
    write_scene(scene, 16.0);
    const test::CaptureRoot root;

    engine::EngineConfig config;
    config.gpu_index = -1;
    config.channels = kGrid;
    config.taps_per_branch = 17;
    config.ring_seconds = 0.5;
    config.block_samples = 32'768;
    config.probe_receivers = 4;
    config.spectrum_transform = 2048;
    // Paced because the pool places its probes on the wall clock.
    config.pace = 2.0;
    config.capture = engine::EngineConfig::Capture{.root = root.path()};
    auto created = engine::Engine::create(config);
    INFO(test::message_of(created));
    REQUIRE(created.has_value());
    engine::Engine& eng = **created;

    const auto opened =
        eng.open_source(std::format("file:///{}?rate={}&format=cf32&center={}",
                                    scene.path.generic_string(), kRate, kCentre));
    INFO(test::message_of(opened));
    REQUIRE(opened.has_value());

    rpc::ServerOptions server_options;
    const rpc::Token token = test::test_token();
    server_options.token.assign(token.begin(), token.end());
    auto served = rpc::Server::create(eng, server_options);
    INFO(test::message_of(served));
    REQUIRE(served.has_value());
    auto connected = rpc::Client::connect("127.0.0.1", (*served)->port(), token);
    INFO(test::message_of(connected));
    REQUIRE(connected.has_value());
    rpc::Client& client = **connected;

    // The first poll builds the detector, before the engine runs.
    REQUIRE(client.detections(0.0, 0.0).has_value());

    std::atomic<bool> finished{false};
    Status ran;
    std::thread runner([&] {
        ran = eng.run();
        finished.store(true);
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(90);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    if (!finished.load()) {
        static_cast<void>(eng.stop());
    }
    runner.join();
    INFO(test::message_of(ran));
    REQUIRE(ran.has_value());

    // The run is over, so the detector is frozen at its last decision. Read
    // the way every client since v0.13.0 reads a list, which also holds the
    // wire to not being shifted twice.
    auto list = client.detections(0.0, 0.0);
    INFO(test::message_of(list));
    REQUIRE(list.has_value());
    rpc::to_band_order(*list, kCentre, static_cast<std::uint32_t>(kRate));

    std::string seen;
    for (const rpc::Detection& detection : list->detections) {
        seen += std::format("{:+} Hz '{}' after {} probes; ", detection.center_hz - kCentre,
                            detection.label.name, detection.label.probes);
    }
    INFO("detections, corrected as a client does: " << seen);

    // The strongest detection on an emitter, which has to be there: a label
    // cannot be missing from a signal nobody detected.
    const auto label_at = [&](const Placed& emitter) {
        const rpc::Detection* best = nullptr;
        for (const rpc::Detection& detection : list->detections) {
            if (near(emitter, detection.center_hz) &&
                (best == nullptr || detection.snr_2500_db > best->snr_2500_db)) {
                best = &detection;
            }
        }
        INFO(emitter.name << " was detected");
        REQUIRE(best != nullptr);
        return best->label.name;
    };
    const std::string mid_carrier = label_at(kMidCarrier);
    REQUIRE(label_at(kMidDmr) == "DMR");
    REQUIRE(mid_carrier == "CW");
    CHECK(label_at(kTopDmr) == "DMR");
    CHECK(label_at(kTopCarrier) == mid_carrier);

    // Automatic digital voice, the rule the desktop and the gateway share.
    const ui::DvSpawnPlan plan = ui::plan_dv_spawns(list->detections, {}, 8);
    const auto opens_on = [&](const Placed& emitter) {
        return std::ranges::any_of(plan.open, [&](const ui::DvSpawn& spawn) {
            return near(emitter, static_cast<dsp::Hertz>(std::llround(spawn.centre_hz)));
        });
    };
    REQUIRE(opens_on(kMidDmr));
    CHECK(opens_on(kTopDmr));

    // The live annotations, filed as the source closes.
    REQUIRE(client.close_source().has_value());
    const auto found = client.capture_search(rpc::CaptureQuery{});
    INFO(test::message_of(found));
    REQUIRE(found.has_value());
    REQUIRE_FALSE(found->hits.empty());
    check_places(found->hits, [](const rpc::CaptureHit& hit) {
        return hit.freq_lower_hz + (hit.freq_upper_hz - hit.freq_lower_hz) / 2;
    });
}

// REJECTS: an offline index that files a signal at the top of the band one
// sample rate below where it was transmitted.
TEST_CASE("the offline index files a signal in the top half channel where it is",
          "[gpu][capture][index][top_channel]") {
    REVENANT_NEEDS_GPU();

    // index_segment reads the rate, the format and the centre from the
    // SigMF file beside the samples, so the scene is written as a segment.
    const SceneFile scene;
    constexpr double kSeconds = 4.0;
    write_scene(scene, kSeconds);
    const test::CaptureRoot root;
    const std::filesystem::path data =
        root.path() / ("scene" + std::string(capture::kDataExtension));
    std::filesystem::rename(scene.path, data);
    {
        std::ofstream meta(root.path() / ("scene" + std::string(capture::kMetaExtension)));
        meta << std::format(
            R"({{"global": {{"core:datatype": "cf32_le", "core:sample_rate": {}, )"
            R"("core:version": "1.0.0"}}, "captures": [{{"core:sample_start": 0, )"
            R"("core:frequency": {}}}], "annotations": []}})",
            kRate, kCentre);
        REQUIRE(meta.good());
    }

    capture::SegmentInfo info;
    info.sample_count = static_cast<std::uint64_t>(kSeconds * static_cast<double>(kRate));
    info.rate = kRate;
    info.center = kCentre;
    info.format = source::SampleFormat::Cf32;

    capture::IndexOptions options;
    options.channels = kGrid;
    options.channels_yield_to_source = false;
    const auto indexed = capture::index_segment(data.string(), info, options);
    INFO(test::message_of(indexed));
    REQUIRE(indexed.has_value());
    REQUIRE_FALSE(indexed->annotations.empty());
    check_places(indexed->annotations, [](const capture::Annotation& annotation) {
        return annotation.freq_lower + (annotation.freq_upper - annotation.freq_lower) / 2;
    });
}
