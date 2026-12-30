#include "tests/gateway/fixtures.h"

#include <algorithm>
#include <array>
#include <format>
#include <stdexcept>

#include "tests/gateway/support/cases.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/events.h"
#include "tools/gateway/frames.h"
#include "tools/gateway/opening.h"
#include "tools/gateway/settings.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway::fixtures {

namespace {

// Self-signed for this file, its private key thrown away.
constexpr std::string_view kCertificate =
    "MIIBszCCAVigAwIBAgIUFvKtqFrX/dwt01Da9RRfZFqP76IwCgYIKoZIzj0EAwIwGzEZMBcGA1UE"
    "AwwQcmV2ZW5hbnQtZ2F0ZXdheTAgFw0yNjEyMjYwMTU1NTRaGA8yMTI2MTIwMjAxNTU1NFowGzEZ"
    "MBcGA1UEAwwQcmV2ZW5hbnQtZ2F0ZXdheTBZMBMGByqGSM49AgEGCCqGSM49AwEHA0IABIKcnogl"
    "UYRW3ZWFUxKI0ETwjOIaAF+bhkLsojvSOoyptB9o8WKWAvWWnAlvQt4bt9Jl10B0sHBNGXvqmPU5"
    "WpijeDB2MB0GA1UdDgQWBBS12+N8/ZBW95/oA7nQUaAy9ZszlzAfBgNVHSMEGDAWgBS12+N8/ZBW"
    "95/oA7nQUaAy9ZszlzAPBgNVHRMBAf8EBTADAQH/MA4GA1UdDwEB/wQEAwIHgDATBgNVHSUEDDAK"
    "BggrBgEFBQcDATAKBggqhkjOPQQDAgNJADBGAiEA28XvwrcWh/Q/Wik2gtodbx6SiDlXpmUNtwDV"
    "uyEnHFwCIQCXjIyeQXHR3NXVrc2eieymBqtZFRLB/jYnVlFP/QUbFQ==";

constexpr std::string_view kDevice = "q7w3Zk1VdY0sPp2cR9nTfA";

[[nodiscard]] ByteView view_of(std::string_view text)
{
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

[[nodiscard]] std::string text_of(ByteView bytes)
{
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

// One item to a line, so a change shows as the line it is.
[[nodiscard]] std::string lines(const std::vector<std::string>& items)
{
    std::string out = "[\n";
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += "    " + items[i] + (i + 1 < items.size() ? ",\n" : "\n");
    }
    return out + "  ]";
}

struct Member {
    std::string_view key;
    std::string json;
};
[[nodiscard]] std::string document(const std::vector<Member>& members)
{
    std::string out = "{\n";
    for (std::size_t i = 0; i < members.size(); ++i) {
        out += std::format("  \"{}\": {}{}\n", members[i].key, members[i].json,
                           i + 1 < members.size() ? "," : "");
    }
    return out + "}\n";
}

[[nodiscard]] std::string sign(const SigningKey& key, std::string_view purpose, ByteView nonce,
                               ByteView fingerprint)
{
    return base64(key.sign(opening_message(purpose, nonce, fingerprint)));
}

[[nodiscard]] std::string pair_message(const SigningKey& key, ByteView code, std::string_view sig,
                                       int version = 1)
{
    return JsonObject()
        .add_u64("id", 1)
        .add_string("op", "pair")
        .add_raw("args", JsonObject()
                             .add_i64("v", version)
                             .add_string("code", base64url(code))
                             .add_string("name", "Kitchen phone")
                             .add_string("key", base64(key.public_key()))
                             .add_string("sig", sig)
                             .str())
        .str();
}

[[nodiscard]] std::string auth_message(std::string_view device, std::string_view sig,
                                       std::string_view resume = {}, int version = 1)
{
    JsonObject args;
    args.add_i64("v", version).add_string("device", device).add_string("sig", sig);
    if (!resume.empty()) {
        args.add_string("resume", resume);
    }
    return JsonObject().add_u64("id", 1).add_string("op", "auth").add_raw("args", args.str()).str();
}

// ---- What the examples are about ------------------------------------------------

[[nodiscard]] rpc::GainStage tuner_stage()
{
    rpc::GainStage stage;
    stage.name = "tuner";
    stage.max_db = 49.6;
    stage.steps_db = {0.0, 0.9, 1.4, 20.7, 49.6};
    stage.has_auto = true;
    stage.in_force_db = 20.7;
    return stage;
}

[[nodiscard]] Receiver example_clamped()
{
    Receiver r;
    r.vrx = 4;
    r.n = 2;
    r.hz = 100'112'500;
    r.params.demod = rpc::Demod::Usb;
    r.params.passband_low = 200;
    r.params.passband_high = 40'000;
    r.params.squelch_dbfs = -72.5;
    r.params.nb_enabled = true;
    r.params.notches[0] = {true, 1200, 40.0, 100};
    r.placement.channel_rate = 48'000;
    r.placement.residual = {-2'000, 1};
    r.placement.bandwidth_clamped = true;
    r.placement.granted_low = 200;
    r.placement.granted_high = 22'000;
    r.placement.clamp_reason = "the channel is 48 kHz wide";
    r.demod_rate = 48'000;
    r.audio_rate = 48'000;
    r.mix = {-6.0, false, true, false};
    return r;
}

[[nodiscard]] EngineSummary example_engine()
{
    EngineSummary e{true, true, true, rpc::EngineInfo{}};
    e.info->device.name = "Example GPU";
    e.info->device.driver_version = 4'194'304;
    e.info->device.vendor = "Example";
    e.info->grid = {64, 16, 32};
    e.info->source_rate = 2'400'000;
    e.info->channel_rate = 75'000;
    e.info->channel_spacing = 37'500;
    e.info->spectrum.bins = 16'384;
    e.info->spectrum.bin_width = {9375, 64};
    e.info->realtime_factor = 1.0;
    e.info->ring_seconds = 2.5;
    return e;
}

[[nodiscard]] std::string example_sources()
{
    ListedSource radio;
    radio.source.uri = "rtlsdr://00000001?freq=100000000&rate=2400000";
    radio.source.display_name = "RTL-SDR Blog V4";
    radio.source.backend = "rtlsdr";
    radio.source.serial = "00000001";
    radio.source.tune_ranges = {{24'000'000, 1'766'000'000, 1}};
    radio.source.min_rate = 225'001;
    radio.source.max_rate = 3'200'000;
    radio.source.gain_stages = {tuner_stage()};
    radio.source.offset_tuning_available = true;
    radio.source.direct_sampling_available = true;
    radio.label = "Roof";
    radio.saved_uri = "rtlsdr://00000001?freq=99500000&rate=2400000&gain=20.7";
    ListedSource busy;
    busy.source.uri = "hackrf://0";
    busy.source.display_name = "HackRF One";
    busy.source.backend = "hackrf";
    busy.source.unavailable = "another program has it open";
    busy.index = 1;
    return sources_json({radio, busy});
}

[[nodiscard]] rpc::PassbandFrame example_passband()
{
    rpc::PassbandFrame f;
    f.notch_marks = {{1200.0, 100.0, 40.0, 0}};
    f.carriers = {{-850.0, 30.0, -61.5F, 2.0F}};
    f.audio_power_db = {-80.0F, -70.0F};
    f.audio_bin_hz = 46.875;
    return f;
}

[[nodiscard]] rpc::PassbandFrame example_symbols(rpc::SymbolKind kind)
{
    rpc::PassbandFrame f;
    rpc::SymbolScope s;
    s.kind = kind;
    s.symbol_rate_hz = 4800.0;
    s.error_rms = 0.045F;
    s.timing_offset = -0.12F;
    s.rate_error_ppm = 1.5F;
    if (kind == rpc::SymbolKind::Levels) {
        s.points = {2.94F, -1.02F, 0.98F, -3.05F};
        s.ideal = {-3.0F, -1.0F, 1.0F, 3.0F};
        s.eye_trace_length = 4;
        s.eye = {2.9F, 2.1F, -0.4F, -1.0F, -1.0F, 0.2F, 0.7F, 1.0F};
    } else {
        s.points = {0.71F, 0.69F, -0.72F, 0.7F};
        s.ideal = {0.707F, 0.707F, -0.707F, 0.707F, -0.707F, -0.707F, 0.707F, -0.707F};
    }
    f.symbols = s;
    return f;
}

[[nodiscard]] rpc::DetectionList example_detections()
{
    rpc::Detection station;
    station.id = 9'007'199'254'740'993;  // past what a JSON number holds
    station.center_hz = 99'500'000;
    station.bandwidth_hz = 180'000;
    station.snr_2500_db = 48.25;
    station.confidence = 0.98;
    station.margin_confidence = 0.9;
    station.concentration = 0.12;
    station.state = rpc::TrackState::Live;
    station.first_seen = 2'400'000;
    station.last_seen = 24'000'000;
    station.label = {.kind = rpc::LabelKind::AnalogModulation,
                     .name = "wfm",
                     .confidence = 0.97,
                     .may_drive = true};
    station.label.hd_hybrid = true;
    rpc::Detection data = station;
    data.id = 12;
    data.center_hz = 100'112'500;
    data.bandwidth_hz = 12'500;
    data.snr_2500_db = 21.0;
    data.state = rpc::TrackState::Held;
    data.label = {.kind = rpc::LabelKind::Protocol,
                  .name = "P25",
                  .confidence = 0.8,
                  .may_drive = true,
                  .symbol_rate_hz = 4800.0};
    rpc::DetectionList list;
    list.detections = {station, data};
    list.decisions = 40;
    list.total = 2;
    list.detection_threshold_db = 8.0;
    list.noise_floor_dbfs = -96.5;
    return list;
}

[[nodiscard]] std::vector<ListenAddress> example_hosts()
{
    return {{0xC0000218, 24, NetworkKind::Lan}, {0xC6336418, 24, NetworkKind::ZeroTier}};
}

[[nodiscard]] const Cases& part_cases()
{
    static const Cases cases = [] {
        Cases c;
        for (const auto add : {add_controls, add_tuning, add_speech, add_decoders, add_rds,
                               add_images, add_bursts, add_voice, add_library, add_replay,
                               add_memories, add_plugins}) {
            add(c);
        }
        return c;
    }();
    return cases;
}

[[nodiscard]] std::string message(std::uint64_t id, std::string_view op, std::string_view args = {})
{
    JsonObject o;
    o.add_u64("id", id).add_string("op", op);
    if (!args.empty()) {
        o.add_raw("args", args);
    }
    return o.str();
}

// ---- Frames ------------------------------------------------------------------------

[[nodiscard]] std::string base64_field(const std::vector<std::uint8_t>& bytes)
{
    return json_string(base64(bytes));
}

void add_frames(std::map<std::string, std::string>& files)
{
    std::vector<std::string> good;
    std::vector<std::string> bad;
    const auto add = [&](std::string_view name, const Bytes& frame, const JsonObject& values) {
        const std::string file = std::format("{}.bin", name);
        files["frames/" + file] = text_of(frame);
        good.push_back(JsonObject()
                           .add_string("file", file)
                           .add_u64("type", frame[4])
                           .add_raw("values", values.str())
                           .str());
    };
    const auto refuse_frame = [&](std::string_view name, const Bytes& frame, std::string_view why) {
        const std::string file = std::format("bad-{}.bin", name);
        files["frames/" + file] = text_of(frame);
        bad.push_back(JsonObject().add_string("file", file).add_string("why", why).str());
    };

    add("json", encode_json_frame(ping_event()), JsonObject().add_string("json", ping_event()));

    const auto spectrum = [&](std::string_view name, const SpectrumRow& row) {
        const Bytes body = encode_spectrum(row);
        add(name, encode_frame(FrameType::Spectrum, body),
            JsonObject()
                .add_u64("view", row.view)
                .add_u64("flags", body[1])
                .add_u64("sequence", row.sequence)
                .add_string("timeNs", std::to_string(row.time_ns))
                .add_double("leftHz", row.left_hz)
                .add_double("spanHz", row.span_hz)
                .add_double("zeroDb", static_cast<double>(row.zero_db))
                .add_double("stepDb", static_cast<double>(row.step_db))
                .add_double("traceZeroDb", static_cast<double>(row.trace_zero_db))
                .add_double("traceStepDb", static_cast<double>(row.trace_step_db))
                .add_u64("width", row.px.size())
                .add_raw("row", base64_field(row.px))
                .add_raw("trace", base64_field(row.trace)));
    };
    SpectrumRow row;
    row.sequence = 7;
    row.time_ns = kNoonNs;
    row.left_hz = 98'800'000.0;
    row.span_hz = 2'400'000.0;
    row.zero_db = -110.5F;
    row.step_db = 0.25F;
    row.trace_zero_db = -112.0F;
    row.trace_step_db = 0.125F;
    row.px = {0, 1, 40, 200, 255, 200, 40, 1};
    row.trace = {0, 0, 30, 180, 250, 180, 30, 0};
    spectrum("spectrum", row);
    row.view = 1;
    row.flags = kRowHistory | kRowGap;
    row.trace.clear();
    row.left_hz = 99'499'000.5;
    row.span_hz = 2'000.25;
    spectrum("spectrum-history", row);

    const auto sound = [&](std::string_view name, const SoundPacket& p) {
        add(name, encode_frame(FrameType::Sound, encode_sound(p)),
            JsonObject()
                .add_u64("sequence", p.sequence)
                .add_string("timeNs", std::to_string(p.time_ns))
                .add_u64("channels", p.channels)
                .add_raw("opus", base64_field(p.opus)));
    };
    // F8 is a 20 ms mono CELT packet with one frame, FC the same in stereo;
    // FF FE after it is what libopus writes for silence.
    sound("sound-mono", SoundPacket{0, kNoonNs, 1, {0xF8, 0xFF, 0xFE}});
    sound("sound-stereo", SoundPacket{51, kNoonNs + 1'020'000'000, 2, {0xFC, 0xFF, 0xFE}});

    const auto passband = [&](std::string_view name, const PassbandRow& p) {
        add(name, encode_frame(FrameType::Passband, encode_passband(p)),
            JsonObject()
                .add_u64("vrx", p.vrx)
                .add_u64("sequence", p.sequence)
                .add_string("timeNs", std::to_string(p.time_ns))
                .add_double("firstBinHz", p.first_bin_hz)
                .add_double("binHz", p.bin_hz)
                .add_double("zeroDb", static_cast<double>(p.zero_db))
                .add_double("stepDb", static_cast<double>(p.step_db))
                .add_double("audioZeroDb", static_cast<double>(p.audio_zero_db))
                .add_double("audioStepDb", static_cast<double>(p.audio_step_db))
                .add_raw("bins", base64_field(p.bins))
                .add_raw("rawBins", base64_field(p.raw_bins))
                .add_raw("audioBins", base64_field(p.audio_bins)));
    };
    PassbandRow band;
    band.vrx = 3;
    band.sequence = 19;
    band.time_ns = kNoonNs;
    band.first_bin_hz = 99'350'000.0;
    band.bin_hz = 292.96875;
    band.zero_db = -120.0F;
    band.step_db = 0.5F;
    band.bins = {0, 64, 128, 255};
    passband("passband", band);
    band.raw_bins = {1, 65, 129, 255};
    band.audio_bins = {9, 8, 7};
    band.audio_zero_db = -90.0F;
    band.audio_step_db = 0.25F;
    passband("passband-raw-audio", band);

    const auto image_frame = [&](std::string_view name, const ImageRows& image) {
        add(name, encode_frame(FrameType::Image, encode_image(image)),
            JsonObject()
                .add_u64("image", image.image)
                .add_u64("firstRow", image.first_row)
                .add_u64("rows", image.rows)
                .add_u64("flags", image.flags)
                .add_u64("width", image.width)
                .add_u64("colour", image.colour)
                .add_raw("px", base64_field(image.px)));
    };
    const Bytes four{255, 0, 0, 0, 255, 0, 0, 0, 255, 9, 9, 9};
    image_frame("image", {5, 16, 2, 2, 1, four});
    image_frame("image-after-loss", {5, 40, 2, 2, 1, four, kImageLost});
    image_frame("image-end", {5, 42, 0, 2, 1, {}});
    image_frame("image-end-after-loss", {5, 42, 0, 2, 1, {}, kImageLost});

    refuse_frame("length-zero", {0, 0, 0, 0}, "a length of 0 closes the connection");
    refuse_frame("length-over-limit", {1, 0, 128, 0, 0},
                 "a length over 8 MiB closes the connection");
    Bytes cut = encode_spectrum(row);
    cut.pop_back();
    refuse_frame("spectrum-short", encode_frame(FrameType::Spectrum, cut),
                 "the row is shorter than its width");
    refuse_frame("image-short", encode_frame(FrameType::Image, Bytes(17, 1)),
                 "the pixels are fewer than the rows need");

    const Bytes unknown = {4, 0, 0, 0, 200, 1, 2, 3};
    files["frames/skip-unknown-type.bin"] = text_of(unknown);
    files["frames/frames.json"] =
        document({{"about", json_string("Each file is one frame as it is on the wire, header "
                                        "included. Bytes are in base64.")},
                  {"frames", lines(good)},
                  {"refused", lines(bad)},
                  {"skipped", lines({JsonObject()
                                         .add_string("file", "skip-unknown-type.bin")
                                         .add_u64("type", 200)
                                         .str()})}});
}

}  // namespace

SigningKey written_key(std::string_view text)
{
    auto key = SigningKey::from_scalar(sha256(view_of(text)));
    if (!key) {
        throw std::runtime_error("the text makes no key");
    }
    return std::move(*key);
}

Bytes written_bytes(std::string_view text, std::size_t count)
{
    const Digest digest = sha256(view_of(text));
    return {digest.begin(), digest.begin() + static_cast<std::ptrdiff_t>(count)};
}

OpeningSetup opening_setup()
{
    return {sha256(*from_base64(kCertificate)), written_bytes("the code", 16),
            written_key("the client's key").public_key(), std::string(kDevice)};
}

std::vector<OpeningCase> opening_cases()
{
    const OpeningSetup setup = opening_setup();
    const SigningKey key = written_key("the client's key");
    const SigningKey other = written_key("somebody else's key");
    const Bytes nonce = written_bytes("this connection's nonce", 32);
    const Bytes old_nonce = written_bytes("an earlier connection's nonce", 32);
    const Digest relay = sha256(view_of("another server's certificate"));
    const auto sig = [&](std::string_view purpose) {
        return sign(key, purpose, nonce, setup.fingerprint);
    };

    std::vector<OpeningCase> out;
    const auto pair = [&](std::string name, std::string state, std::string text, std::string error) {
        out.push_back({std::move(name), std::move(state), false, nonce, std::move(text),
                       error.empty(), std::move(error)});
    };
    const auto auth = [&](std::string name, bool paired, std::string text, std::string error) {
        out.push_back({std::move(name), "none", paired, nonce, std::move(text), error.empty(),
                       std::move(error)});
    };

    const std::string good_pair = pair_message(key, setup.code, sig("pair"));
    pair("pair", "showing", good_pair, "");
    pair("pair with a wrong code", "showing",
         pair_message(key, written_bytes("another code", 16), sig("pair")), "code_wrong");
    pair("pair when no code was ever shown", "none", good_pair, "code_wrong");
    pair("pair with a spent code", "spent", good_pair, "code_expired");
    pair("pair with a cancelled code", "cancelled", good_pair, "code_expired");
    pair("pair with a code older than 10 minutes", "tooOld", good_pair, "code_expired");
    pair("pair signed for auth", "showing", pair_message(key, setup.code, sig("auth")), "bad_sig");
    pair("pair signed by another key", "showing",
         pair_message(key, setup.code, sign(other, "pair", nonce, setup.fingerprint)), "bad_sig");
    pair("pair relayed through another server", "showing",
         pair_message(key, setup.code, sign(key, "pair", nonce, relay)), "bad_sig");
    pair("pair with a version from the future", "showing",
         pair_message(key, setup.code, sig("pair"), 9), "");
    pair("pair with version 0", "showing", pair_message(key, setup.code, sig("pair"), 0),
         "bad_args");
    out.push_back({"pair with a key already paired", "showing", true, nonce, good_pair, true, ""});

    auth("auth", true, auth_message(kDevice, sig("auth")), "");
    auth("auth with a resume token", true,
         auth_message(kDevice, sig("auth"), base64url(written_bytes("a session", 16))), "");
    auth("auth of a revoked or unknown device", false, auth_message(kDevice, sig("auth")),
         "revoked");
    auth("auth with a signature over an earlier nonce", true,
         auth_message(kDevice, sign(key, "auth", old_nonce, setup.fingerprint)), "bad_sig");
    auth("auth relayed through another server", true,
         auth_message(kDevice, sign(key, "auth", nonce, relay)), "bad_sig");
    auth("auth signed for pair", true, auth_message(kDevice, sig("pair")), "bad_sig");
    auth("auth signed by another key", true,
         auth_message(kDevice, sign(other, "auth", nonce, setup.fingerprint)), "bad_sig");
    auth("auth with a signature that is not base64", true, auth_message(kDevice, "?"), "bad_sig");

    for (const auto& [name, text] : std::vector<std::pair<std::string, std::string>>{
             {"another command first", message(1, "listSources")},
             {"no id", R"({"op":"auth","args":{"v":1}})"},
             {"not JSON", "hello"}}) {
        out.push_back({name, "none", true, nonce, text, false, ""});
    }
    return out;
}

std::vector<CommandCase> command_cases()
{
    std::vector<CommandCase> out;
    std::uint64_t id = 1;
    const auto valid = [&](std::string_view op, std::string_view args, std::string result = "{}") {
        out.push_back({std::string(op), message(++id, op, args), std::move(result), {}});
    };
    const auto invalid = [&](std::string name, std::string_view op, std::string_view args,
                             std::string_view error = code::kBadArgs) {
        out.push_back({std::move(name), message(++id, op, args), {}, std::string(error)});
    };
    const std::string receiver = receiver_fields(example_receiver()).str();
    const std::string mix = mix_fields({{3, example_receiver().mix}, {4, example_clamped().mix}}, 6.0).str();

    valid("unpair", "");
    valid("rename", R"({"name":"Bedroom tablet"})", R"({"name":"Bedroom tablet"})");
    valid("pong", "", "");
    valid("takeOver", "", R"({"held":true})");
    valid("release", "");
    valid("exit", "", R"({"engine":"stopped"})");
    valid("exit", "", R"({"engine":"leftRunning","reason":"notStartedHere"})");
    valid("exit", "", R"({"engine":"leftRunning","reason":"inUse","holder":"Desktop"})");
    valid("foreground", R"({"on":false})", R"({"on":false})");
    valid("engineInfo", "", engine_info_json(example_engine()));
    valid("restartEngine", "");
    valid("streamStats", "",
          R"({"audio":[{"vrx":3,"framesDropped":0,"dropEvents":0,"backlogFrames":2,"bufferMs":500}],)"
          R"("decoders":[{"vrx":3,"decoder":"pocsag","messagesDropped":0,"backlog":1}],)"
          R"("mix":{"lateFrames":0,"realigned":1,"skippedMs":12.5,"overranMs":0,"missingMs":40,)"
          R"("gaps":2},"rows":{"sent":600,"replaced":3}})");
    valid("listSources", "", example_sources());
    valid("labelSource", R"({"serial":"00000001","label":"Roof"})",
          R"({"serial":"00000001","label":"Roof"})");
    valid("openSource", R"({"uri":"rtlsdr://00000001?freq=100000000&rate=2400000"})",
          source_fields(example_source()).str());
    SourceState recording;
    recording.open = recording.running = true;
    recording.uri =
        "file:///C:/recordings/old.raw?rate=96000&format=cs16&center=7100000&pace=1";
    recording.name = "old.raw";
    recording.backend = "file";
    recording.center_hz = 7'100'000;
    recording.rate_hz = 96'000;
    recording.epoch = 2;
    recording.pace = 1.0;
    recording.native_format = "cs16";
    recording.length_samples = 9'600'000;
    valid("openSource",
          R"({"uri":"file:///C:/recordings/old.raw","centerHz":7100000,"sampleRate":96000,)"
          R"("format":"cs16"})",
          source_fields(recording).str());
    valid("closeSource", "");
    valid("setCenter", R"({"hz":101000000})",
          JsonObject().add_i64("grantedHz", 101'000'000).add_raw("removed", json_list({receiver})).str());
    valid("setGain", R"({"stage":"tuner","db":21})", R"({"stage":"tuner","grantedDb":20.7})");
    valid("setGainAuto", R"({"stage":"tuner","on":true})", R"({"stage":"tuner","on":true})");
    valid("setView", R"({"view":"main","centerHz":100000000,"spanHz":2400000,"widthPx":1179})",
          R"({"view":"main","on":true,"centerHz":100000000,"spanHz":2400000,"widthPx":1179,"maxRate":60})");
    valid("setView", R"({"view":"lens","on":false})", R"({"view":"lens","on":false})");
    valid("history", R"({"view":"main","rows":300})", R"({"rows":300})");
    valid("addVrx", R"({"hz":99500000,"mode":"wfm"})", receiver);
    valid("addVrx",
          R"({"hz":100112500,"mode":"usb","lowHz":200,"highHz":40000,"squelchDbfs":-72.5,)"
          R"("noise":{"blanker":true,"notches":[{"offsetHz":1200,"widthHz":100,"depthDb":40,"on":true}]},)"
          R"("mix":{"gainDb":-6,"solo":true},"n":2})",
          receiver_fields(example_clamped()).str());
    valid("tune", R"({"vrx":3,"hz":99500000})", receiver);
    valid("setMode", R"({"vrx":3,"mode":"wfm"})", receiver);
    valid("setBandwidth", R"({"vrx":3,"hz":180000})", receiver);
    valid("setEdges", R"({"vrx":3,"lowHz":-90000,"highHz":90000})", receiver);
    valid("setSquelch", R"({"vrx":3,"dbfs":-200})", receiver);
    valid("setAgc", R"({"vrx":3,"on":true,"attackMs":10,"decayMs":500})", receiver);
    valid("setMix", R"({"vrx":4,"gainDb":-6,"solo":true})", mix);
    valid("setMix", R"({"voiceGainDb":6})", mix);
    valid("passband", R"({"vrx":3,"on":true,"raw":true})", R"({"vrx":3,"on":true})");
    valid("audio", R"({"on":true,"vrx":3,"stereo":true})", R"({"on":true,"vrx":3,"stereo":true})");
    valid("setSetting", R"({"name":"waterfallTheme","value":"glacier"})",
          setting_reply({"waterfallTheme", R"("glacier")", true, false}));
    valid("setSetting", R"({"name":"waterfallTheme","value":null})",
          setting_reply({"waterfallTheme", R"("aurora")", false, false}));
    valid("setSetting", R"({"name":"floorDb","value":-110.5})",
          setting_reply({"floorDb", "-110.5", true, false}));
    valid("setSetting", R"({"name":"highRateAudio","value":true})",
          setting_reply({"highRateAudio", "true", true, true}));
    valid("removeVrx", R"({"vrx":3})", receiver);

    invalid("tune without a receiver", "tune", R"({"hz":99500000})");
    invalid("tune to text", "tune", R"({"vrx":3,"hz":"99500000"})");
    invalid("tune to half a hertz", "tune", R"({"vrx":3,"hz":99500000.5})");
    invalid("a frequency below 0", "setCenter", R"({"hz":-1})");
    invalid("an unknown mode", "setMode", R"({"vrx":3,"mode":"fm"})");
    invalid("edges the wrong way round", "setEdges", R"({"vrx":3,"lowHz":5000,"highHz":-5000})");
    invalid("one edge without the other", "addVrx", R"({"hz":99500000,"lowHz":-5000})");
    invalid("a blanker outside 3 to 40 dB", "addVrx", R"({"hz":99500000,"noise":{"blankerDb":50}})");
    invalid("five notches", "addVrx",
            R"({"hz":99500000,"noise":{"notches":[)"
            R"({"offsetHz":1,"widthHz":100,"depthDb":40,"on":true},)"
            R"({"offsetHz":2,"widthHz":100,"depthDb":40,"on":true},)"
            R"({"offsetHz":3,"widthHz":100,"depthDb":40,"on":true},)"
            R"({"offsetHz":4,"widthHz":100,"depthDb":40,"on":true},)"
            R"({"offsetHz":5,"widthHz":100,"depthDb":40,"on":true}]}})");
    invalid("a gain above 12 dB", "setMix", R"({"vrx":3,"gainDb":13})");
    invalid("a mix change that names nothing", "setMix", R"({"gainDb":0})");
    invalid("a view that does not exist", "setView", R"({"view":"third","on":false})");
    invalid("a view without a span", "setView", R"({"view":"main","centerHz":100000000,"widthPx":1179})");
    invalid("a view 63 pixels wide", "setView",
            R"({"view":"main","centerHz":100000000,"spanHz":2400000,"widthPx":63})");
    invalid("more than 1024 rows", "history", R"({"view":"main","rows":1025})");
    invalid("on as a number", "audio", R"({"on":1})");
    invalid("args that are a list", "engineInfo", "[]");
    invalid("an empty address", "openSource", R"({"uri":""})");
    invalid("a recording's centre of 0", "openSource",
            R"({"uri":"file:///C:/recordings/evening.wav","centerHz":0})");
    invalid("a recording's centre as text", "openSource",
            R"({"uri":"file:///C:/recordings/evening.wav","centerHz":"7100000"})");
    invalid("a recording's rate with a fraction", "openSource",
            R"({"uri":"file:///C:/recordings/evening.wav","sampleRate":48000.5})");
    invalid("a recording's rate above 1 GS/s", "openSource",
            R"({"uri":"file:///C:/recordings/evening.wav","sampleRate":1000000001})");
    invalid("a recording's format nobody reads", "openSource",
            R"({"uri":"file:///C:/recordings/evening.wav","format":"cs32"})");
    invalid("an operation nobody has", "makeTea", "", code::kUnknownOp);
    for (const Cases::Command& c : part_cases().commands) {
        out.push_back({c.name, message(++id, c.op, c.args), c.result, c.error});
    }
    return out;
}

std::vector<EventCase> event_cases()
{
    const auto to_ns = [](std::uint64_t sample) {
        return kNoonNs + static_cast<std::int64_t>(sample) * 1'000'000'000 / 2'400'000;
    };
    const rpc::DetectionList detections = example_detections();
    rpc::SourceStats stats;
    stats.samples_delivered = 9'007'199'254'740'993;
    stats.samples_lost = 131'072;
    stats.overrun_events = 1;
    stats.front_end = rpc::FrontEndState::Steady;
    stats.front_end_slope = 0.02;
    stats.front_end_floor_lift_db = 0.4;

    SourceState file = example_source();
    file.uri = "file:C:/Recordings/example.cs16";
    file.name = "example.cs16";
    file.backend = "file";
    file.can_retune = false;
    file.low_hz = file.high_hz = 0;
    file.live = false;
    file.gains.clear();
    file.native_format = "cs16";
    file.length_samples = 72'000'000;
    file.pace = 1.0;
    file.epoch = 2;

    std::vector<EventCase> out{
        {"hello", event("hello", JsonObject()
                                     .add_i64("v", kProtocolVersion)
                                     .add_i64("min", kOldestProtocolVersion)
                                     .add_string("nonce", base64(written_bytes(
                                                              "this connection's nonce", 32))))},
        {"bye", bye_event("revoked")},
        {"bye, nothing taken for 2 minutes", bye_event("stalled")},
        {"ping", ping_event()},
        {"lease held", lease_event("held")},
        {"lease in use", lease_event("inUse", "Kitchen phone", "2026-01-01T12:00:00Z")},
        {"lease lost", lease_event("lost", "Revenant on DESK")},
        {"engine starting", engine_event("starting")},
        {"engine up", engine_event("up")},
        {"engine down", engine_event("down", "The engine stopped.", "exit code 3")},
        {"source open", source_event(example_source())},
        {"source a file", source_event(file)},
        {"source closed", source_event(SourceState{})},
        {"sourceStats", source_stats_event(stats, false, -12.5, 4)},
        {"sourceStats before a view", source_stats_event(stats, false, std::nullopt)},
        {"vrx", receiver_event(example_receiver())},
        {"vrx clamped", receiver_event(example_clamped())},
        {"vrxRemoved", receiver_removed_event(3, 99'500'000, "outsideSpan",
                                              "99.5 MHz is outside the new span.")},
        {"vrxStatus with a fault", receiver_status_event(3, "The sound stopped.")},
        {"vrxStatus recovered", receiver_status_event(3, "")},
        {"vrxStatus with a decoder that ended",
         receiver_status_event(3, "", "pocsag", "The decoder stopped.")},
        {"meter", meter_event({{3, -41.25, true, 0}, {4, -97.5, false, 2}})},
        {"mix", mix_event({{3, example_receiver().mix}, {4, example_clamped().mix}}, 6.0)},
        {"passbandInfo", passband_info_event(4, example_passband())},
        {"passbandInfo with nothing to mark", passband_info_event(4, {})},
        {"passbandInfo with symbols and an eye",
         passband_info_event(4, example_symbols(rpc::SymbolKind::Levels), true)},
        {"passbandInfo with a constellation",
         passband_info_event(4, example_symbols(rpc::SymbolKind::Constellation), true)},
        {"detections", detections_event(
                           detections, 200, [](const rpc::Detection&) { return true; }, to_ns)},
        {"detections with a fault", detections_error_event("The detector is off.")},
        {"settings", settings_event(settings_in_force(
                         {}, 6.0, false, {{"waterfallContrast", "1.25"}}))},
        {"settings with another engine to start",
         settings_event({{"oledBlack", "false", false, false},
                         {"highRateAudio", "true", true, true}})},
    };
    for (const Cases::Event& e : part_cases().events) {
        out.push_back({e.name, e.json});
    }
    return out;
}

std::map<std::string, std::string> all_files()
{
    std::map<std::string, std::string> files;
    files["version.txt"] =
        std::format("protocol {}\nrevision {}\n", kProtocolVersion, kFixtureRevision);

    const OpeningSetup setup = opening_setup();
    const Bytes nonce = written_bytes("this connection's nonce", 32);
    const SigningKey key = written_key("the client's key");
    std::vector<std::string> cases;
    for (const OpeningCase& c : opening_cases()) {
        JsonObject o;
        o.add_string("name", c.name)
            .add_string("code", c.code_state)
            .add_bool("paired", c.paired)
            .add_string("nonce", base64(c.nonce))
            // As text, because some of them are not JSON.
            .add_string("send", c.message)
            .add_bool("opens", c.opens);
        if (c.error.empty()) {
            o.add_null("error");
        } else {
            o.add_string("error", c.error);
        }
        cases.push_back(o.str());
    }
    std::vector<std::string> signatures;
    for (const std::string_view purpose : {"pair", "auth"}) {
        const Bytes signed_bytes = opening_message(purpose, nonce, setup.fingerprint);
        signatures.push_back(JsonObject()
                                 .add_string("purpose", purpose)
                                 .add_string("nonce", base64(nonce))
                                 .add_string("message", base64(signed_bytes))
                                 .add_string("sig", base64(key.sign(signed_bytes)))
                                 .str());
    }
    const auto hosts = example_hosts();
    const auto opened = [&](bool resumed) {
        return opened_reply(1, {.device = std::string(kDevice),
                                .computer = "DESK",
                                .hosts = hosts,
                                .resumed = resumed,
                                .resume = base64url(written_bytes("a session", 16)),
                                .gateway = "0.0.0",
                                .engine = "0.0.0"});
    };
    files["opening.json"] = document(
        {{"certificate", json_string(kCertificate)},
         {"fingerprint", json_string(base64(setup.fingerprint))},
         {"clientKey", JsonObject()
                           .add_string("private", base64(sha256(view_of("the client's key"))))
                           .add_string("public", base64(setup.client_key))
                           .str()},
         {"device", json_string(kDevice)},
         {"code", json_string(base64url(setup.code))},
         {"url", json_string(pairing_url(hosts, 17702, setup.fingerprint, setup.code))},
         {"signatures", lines(signatures)},
         {"cases", lines(cases)},
         {"replies", lines({opened(false), opened(true),
                            error_reply(1, {code::kCodeWrong,
                                            "That is not the code this computer is showing."})})}});

    std::vector<std::string> valid;
    std::vector<std::string> invalid;
    for (const CommandCase& c : command_cases()) {
        JsonObject o;
        o.add_string("name", c.name).add_raw("message", c.message);
        if (!c.error.empty()) {
            invalid.push_back(o.add_string("error", c.error).str());
        } else if (c.result.empty()) {
            valid.push_back(o.add_null("result").str());
        } else {
            valid.push_back(o.add_raw("result", c.result).str());
        }
    }
    files["commands.json"] = document({{"valid", lines(valid)}, {"invalid", lines(invalid)}});

    std::vector<std::string> events;
    for (const EventCase& c : event_cases()) {
        events.push_back(
            JsonObject().add_string("name", c.name).add_raw("message", c.json).str());
    }
    files["events.json"] = document(
        {{"valid", lines(events)},
         {"skipped",
          lines({R"({"name":"an event from a later version","message":{"event":"weather","sky":"blue"}})"})},
         {"tolerated",
          lines({R"({"name":"a field from a later version","message":{"event":"bye","reason":"stopping","again":true}})"})}});

    add_frames(files);
    return files;
}

}  // namespace revenant::gateway::fixtures
