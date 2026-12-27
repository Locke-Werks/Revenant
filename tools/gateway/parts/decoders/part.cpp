#include "tools/gateway/parts/decoders/part.h"
#include "tools/gateway/plain_text.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <map>
#include <type_traits>
#include <utility>
#include <variant>

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kName = "decoders";
constexpr std::string_view kStateKey = "wideband";

// A client that drags the centre sends it many times a second, and a decoder
// started for each would never get to read anything.
constexpr auto kSettle = 300ms;

constexpr std::int64_t kNsInSecond = 1'000'000'000;

// JSON has no whole numbers past this that every reader keeps.
constexpr std::int64_t kMostExact = std::int64_t{1} << 53;

// The start of a text, without half a character at its end.
[[nodiscard]] std::string_view cut_text(std::string_view text, std::size_t most)
{
    if (text.size() <= most) {
        return text;
    }
    std::size_t end = most;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    return text.substr(0, end);
}

[[nodiscard]] std::string hex(std::span<const std::uint8_t> bytes)
{
    constexpr std::string_view digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out += digits[b >> 4U];
        out += digits[b & 0x0FU];
    }
    return out;
}

[[nodiscard]] bool contains(const std::vector<std::string>& names, std::string_view name)
{
    return std::ranges::find(names, name) != names.end();
}

[[nodiscard]] std::optional<Refusal> check_names(const Command& command)
{
    const auto names = texts_arg(command, "names");
    if (!names || std::ranges::any_of(*names, [](const std::string& name) {
            return name.empty() || name.size() > kMostDecoderNameBytes;
        })) {
        return bad(std::format("names must be a list of decoder names of 1 to {} bytes.",
                               kMostDecoderNameBytes));
    }
    return std::nullopt;
}

constexpr Argument kSetDecoders[] = {
    kVrx, {"names", Kind::List, true, 0.0, static_cast<double>(kMostDecoders)}};
constexpr Argument kWidebandDecode[] = {
    {"decoder", Kind::Text, true, 0.0, static_cast<double>(kMostDecoderNameBytes)},
    kOn,
    {"hz", Kind::Whole, kOptional, 1.0, kHz}};

constexpr Operation kOperations[] = {
    {.op = "listDecoders", .slow = true},
    {.op = "setDecoders", .arguments = kSetDecoders, .check = check_names},
    {.op = "widebandDecode", .arguments = kWidebandDecode},
};

class Decoders final : public Part {
public:
    std::string_view name() const override { return kName; }
    std::span<const Operation> operations() const override { return decoders_operations(); }

    Answer<Job> begin(const Command&, Bench&) override
    {
        return Job{.work = [](rpc::Client& client) -> Answer<std::string> {
                       const auto decoders = client.decoders();
                       if (!decoders) {
                           return std::unexpected(engine_refusal(decoders.error()));
                       }
                       const auto plugins = client.vocoder_plugins();
                       return decoders_json(*decoders,
                                            plugins ? voice_modes(*plugins) : std::nullopt);
                   },
                   .after = {}};
    }

    Answer<Outcome> run(const Command& command, Bench& bench) override
    {
        return command.op == "setDecoders" ? set_decoders(command, bench)
                                           : wideband_decode(command, bench);
    }

    void started(Bench& bench) override
    {
        moving_ = false;
        for (Running& running : taps_) {
            running.on.reset();
        }
        start_missing(bench);
        tell(bench);
    }

    void leaving(Bench& bench) override
    {
        for (Running& running : taps_) {
            stop(running, bench);
        }
    }

    void stopped() override
    {
        for (Running& running : taps_) {
            running.on.reset();
        }
        moving_ = false;
        pace_.clear();
    }

    void reset() override
    {
        taps_.clear();
        moving_ = false;
        pace_.clear();
    }

    void source_changed(Bench& bench) override
    {
        const SourceState& radio = bench.radio();
        const std::size_t before = taps_.size();
        for (std::size_t i = 0; i < taps_.size();) {
            Running& running = taps_[i];
            if (!radio.open || running.epoch != radio.epoch) {
                // The engine says so too, before this or after it.
                end(i, bench, "The radio it was reading was closed or changed.");
                continue;
            }
            if (running.on &&
                (running.on->center_hz != radio.center_hz || running.on->rate_hz != radio.rate_hz)) {
                stop(running, bench);
            }
            if (!running.on) {
                moving_ = true;
                due_.reset();
            }
            ++i;
        }
        if (taps_.size() != before) {
            tell(bench);
        }
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (!moving_) {
            return;
        }
        if (!due_) {
            due_ = now + kSettle;
        }
        if (now < *due_) {
            return;
        }
        moving_ = false;
        start_missing(bench);
        tell(bench);
    }

    void receiver_gone(Bench&, std::uint32_t vrx, std::string_view) override
    {
        std::erase_if(pace_, [vrx](const auto& entry) { return entry.first.first == vrx; });
    }

    void decoded(Bench& bench, std::uint32_t vrx, const rpc::DecodedMessage& message,
                 std::int64_t arrived_unix_ns) override
    {
        std::uint32_t tap = 0;
        if (vrx != 0) {
            // Other parts have decoders of their own on the same receivers.
            const auto placed = bench.receiver(vrx);
            if (!placed || !contains(placed->receiver->decoders, message.decoder)) {
                return;
            }
        } else {
            const auto it = find(message.decoder);
            // One the engine sent before the tap was moved carries another number.
            if (it == taps_.end() || !it->on || it->on->engine_tap != message.vrx) {
                return;
            }
            tap = it->shown.tap;
        }
        Pace& pace = pace_[{vrx, message.decoder}];
        // Also when the clock was set back.
        if (arrived_unix_ns < pace.since_ns || arrived_unix_ns - pace.since_ns >= kNsInSecond) {
            pace.since_ns = arrived_unix_ns;
            pace.said = 0;
        }
        if (pace.said >= kMostMessagesASecond) {
            pace.dropped += message.dropped_before + 1;
            return;
        }
        ++pace.said;
        bench.say(decoded_event(vrx, tap, message, arrived_unix_ns,
                                message.dropped_before + std::exchange(pace.dropped, 0)));
    }

    void decoder_ended(Bench& bench, std::uint32_t vrx, const std::string& decoder,
                       const std::string& reason) override
    {
        if (vrx != 0) {
            return;  // the radio tells the client of a receiver's
        }
        const auto it = find(decoder);
        // The end of an earlier subscription may come after a later one was made.
        if (it == taps_.end() || !it->on || !it->on->ended->load()) {
            return;
        }
        it->on.reset();
        end(static_cast<std::size_t>(it - taps_.begin()), bench,
            reason.empty() ? std::string("The engine ended it and gave no reason.")
                           : engine_sentence(reason, "The decoder stopped."));
        tell(bench);
    }

private:
    // What the engine has of a tap.
    struct Subscribed {
        std::uint64_t key = 0;
        std::uint64_t engine_tap = 0;
        std::int64_t center_hz = 0;
        std::uint32_t rate_hz = 0;
        std::uint64_t tap_rate_hz = 0;
        // Set on the connection's thread when the engine ends this one.
        std::shared_ptr<std::atomic<bool>> ended;
    };
    struct Running {
        Tap shown;
        std::uint64_t epoch = 0;
        std::optional<Subscribed> on;  // nothing while the centre moves
    };
    struct Pace {
        std::int64_t since_ns = 0;
        std::uint64_t said = 0;
        std::uint64_t dropped = 0;
    };

    [[nodiscard]] std::vector<Running>::iterator find(std::string_view decoder)
    {
        return std::ranges::find_if(
            taps_, [decoder](const Running& r) { return r.shown.decoder == decoder; });
    }

    void tell(Bench& bench)
    {
        std::vector<Tap> shown;
        for (const Running& running : taps_) {
            shown.push_back(running.shown);
        }
        bench.tell(kStateKey, wideband_event(shown));
    }

    static void stop(Running& running, Bench& bench)
    {
        if (running.on && bench.client() != nullptr) {
            bench.client()->unsubscribe_decoded(running.on->key, running.shown.decoder);
        }
        running.on.reset();
    }

    void end(std::size_t index, Bench& bench, std::string_view reason)
    {
        stop(taps_[index], bench);
        bench.say(wideband_ended_event(taps_[index].shown, reason));
        pace_.erase({0, taps_[index].shown.decoder});
        taps_.erase(taps_.begin() + static_cast<std::ptrdiff_t>(index));
    }

    [[nodiscard]] static Answer<Subscribed> subscribe(Bench& bench, const std::string& decoder,
                                                      std::int64_t hz)
    {
        const SourceState& radio = bench.radio();
        if (!radio.open) {
            return refuse(code::kNoSource, "No radio is open.");
        }
        const std::int64_t offset = hz - radio.center_hz;
        if (std::abs(offset) * 2 > std::int64_t{radio.rate_hz}) {
            return refuse(code::kRefused,
                          std::format("{} MHz is outside the band the radio is receiving.",
                                      static_cast<double>(hz) / 1e6));
        }
        Bench::Feed feed = bench.wideband_feed(decoder);
        auto ended = std::make_shared<std::atomic<bool>>(false);
        const auto made = bench.client()->subscribe_wideband_decoded(
            decoder, offset, std::move(feed.message),
            [ended, pass = std::move(feed.ended)](const std::string& reason) {
                ended->store(true);
                pass(reason);
            },
            std::move(feed.image));
        if (!made) {
            return std::unexpected(engine_refusal(made.error()));
        }
        return Subscribed{.key = made->key,
                          .engine_tap = made->tap,
                          .center_hz = radio.center_hz,
                          .rate_hz = radio.rate_hz,
                          .tap_rate_hz = made->rate,
                          .ended = std::move(ended)};
    }

    static void put(Running& running, Subscribed on, Bench& bench)
    {
        running.shown.rate_hz = on.tap_rate_hz;
        running.epoch = bench.radio().epoch;
        running.on = std::move(on);
    }

    // Those the engine does not have. One it will not have again is ended.
    void start_missing(Bench& bench)
    {
        for (std::size_t i = 0; i < taps_.size();) {
            Running& running = taps_[i];
            if (!running.on) {
                auto on = subscribe(bench, running.shown.decoder, running.shown.hz);
                if (!on) {
                    end(i, bench, on.error().message);
                    continue;
                }
                put(running, std::move(*on), bench);
            }
            ++i;
        }
    }

    [[nodiscard]] Answer<Outcome> set_decoders(const Command& command, Bench& bench)
    {
        const auto vrx = static_cast<std::uint32_t>(command.get_u64("vrx").value_or(0));
        if (!bench.receiver(vrx)) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        std::vector<std::string> names;
        for (std::string& name : texts_arg(command, "names").value_or(std::vector<std::string>())) {
            if (!contains(names, name)) {
                names.push_back(std::move(name));
            }
        }
        const std::vector<std::string> before = bench.wanted_decoders(kName, vrx);
        std::vector<std::string> fresh;
        for (const std::string& name : names) {
            // Also one there already, which starts again if it had ended.
            const Status wanted = bench.want_decoder(kName, vrx, name, true);
            if (!wanted) {
                for (const std::string& undo : fresh) {
                    static_cast<void>(bench.want_decoder(kName, vrx, undo, false));
                }
                return std::unexpected(engine_refusal(wanted.error()));
            }
            if (!contains(before, name)) {
                fresh.push_back(name);
            }
        }
        for (const std::string& name : before) {
            if (!contains(names, name)) {
                static_cast<void>(bench.want_decoder(kName, vrx, name, false));
                pace_.erase({vrx, name});
            }
        }
        bench.mark(vrx, [&names](Receiver& r) { r.decoders = names; });
        return Outcome{.json = set_decoders_json(vrx, names)};
    }

    [[nodiscard]] Answer<Outcome> wideband_decode(const Command& command, Bench& bench)
    {
        const std::string decoder = command.get_string("decoder").value_or("");
        const auto it = find(decoder);
        if (!command.get_bool("on").value_or(false)) {
            if (it != taps_.end()) {
                stop(*it, bench);
                pace_.erase({0, decoder});
                taps_.erase(it);
                tell(bench);
            }
            return Outcome{.json = wideband_off_json(decoder)};
        }
        const SourceState& radio = bench.radio();
        const std::int64_t hz = given(command, "hz")
                                    ? command.get_i64("hz").value_or(0)
                                    : only_frequency(decoder).value_or(radio.center_hz);
        if (it != taps_.end() && it->on && it->shown.hz == hz &&
            it->on->center_hz == radio.center_hz) {
            return Outcome{.json = wideband_json(it->shown)};
        }
        if (it == taps_.end() && taps_.size() >= kMostTaps) {
            return refuse(code::kRefused,
                          std::format("{} decoders are on the whole band already. Stop one first.",
                                      kMostTaps));
        }
        // The new one first, so that a refusal leaves the old one running.
        auto on = subscribe(bench, decoder, hz);
        if (!on) {
            return std::unexpected(on.error());
        }
        Running* running = nullptr;
        if (it != taps_.end()) {
            stop(*it, bench);
            running = &*it;
        } else {
            running = &taps_.emplace_back();
            running->shown.decoder = decoder;
            running->shown.tap = next_tap_++;
        }
        running->shown.hz = hz;
        put(*running, std::move(*on), bench);
        tell(bench);
        return Outcome{.json = wideband_json(running->shown)};
    }

    std::vector<Running> taps_;
    std::uint32_t next_tap_ = 1;
    // Whether a tap waits for the centre to stay where it is, and until when.
    bool moving_ = false;
    std::optional<Clock::time_point> due_;
    std::map<std::pair<std::uint32_t, std::string>, Pace> pace_;  // receiver 0 is the whole band
};

}  // namespace

bool reads_whole_band(const rpc::DecoderInfo& decoder)
{
    // The engine has no field for it. Such a decoder names no receiver mode, and
    // the engine writes that as every mode whose output is complex; one that
    // reads a receiver names its own.
    constexpr std::array<std::string_view, 5> complex{"raw", "p25p1", "dmr", "dstar", "tetra"};
    return decoder.input == rpc::DecoderInput::ComplexBaseband &&
           std::ranges::all_of(
               complex, [&](std::string_view mode) { return contains(decoder.modes, mode); });
}

std::optional<std::int64_t> only_frequency(std::string_view decoder)
{
    struct At {
        std::string_view decoder;
        std::int64_t hz;
    };
    // As core/rpc/decoders.h and the headers under core/decode/ state them.
    constexpr At known[] = {
        {"ble37", 2'402'000'000},      {"ble38", 2'426'000'000},
        {"ble39", 2'480'000'000},      {"gps_l1ca", 1'575'420'000},
        {"gps_l1c", 1'575'420'000},    {"qzss_l1ca", 1'575'420'000},
        {"gps_l2c", 1'227'600'000},    {"gps_l5", 1'176'450'000},
        {"glonass_l1of", 1'602'000'000}, {"beidou_b1i", 1'561'098'000},
        {"gk2a_lrit", 1'692'140'000},  {"goes_hrit", 1'694'100'000},
    };
    const auto* it = std::ranges::find(known, decoder, &At::decoder);
    return it == std::end(known) ? std::nullopt : std::optional(it->hz);
}

std::optional<std::vector<std::string>> voice_modes(const rpc::VocoderPlugins& plugins)
{
    std::vector<std::string> out{"p25p1"};
    for (const rpc::VocoderPluginFile& file : plugins.files) {
        if (!file.loaded) {
            continue;
        }
        for (const rpc::VocoderOfferInfo& offer : file.offers) {
            if (offer.modes.empty()) {
                return std::nullopt;  // an older engine, which is not "none"
            }
            for (const std::string& mode : offer.modes) {
                if (!contains(out, mode)) {
                    out.push_back(mode);
                }
            }
        }
    }
    return out;
}

std::string decoders_json(const std::vector<rpc::DecoderInfo>& decoders,
                          const std::optional<std::vector<std::string>>& voice)
{
    std::vector<std::string> items;
    for (const rpc::DecoderInfo& d : decoders) {
        const bool whole = reads_whole_band(d);
        items.push_back(JsonObject()
                            .add_string("name", d.name)
                            .add_string("description", plain_text(d.description, kMostPlainSentence))
                            .add_string("input", d.input == rpc::DecoderInput::ComplexBaseband
                                                     ? "complexBaseband"
                                                     : "realAudio")
                            .add_raw("modes", whole ? "[]" : strings(d.modes))
                            .add_bool("wideband", whole)
                            .str());
    }
    JsonObject out;
    out.add_raw("decoders", json_list(items));
    if (voice) {
        out.add_raw("voiceModes", strings(*voice));
    } else {
        out.add_null("voiceModes");
    }
    return out.str();
}

std::string set_decoders_json(std::uint32_t vrx, const std::vector<std::string>& names)
{
    return JsonObject().add_u64("vrx", vrx).add_raw("decoders", strings(names)).str();
}

std::string wideband_json(const Tap& tap)
{
    return JsonObject()
        .add_string("decoder", tap.decoder)
        .add_bool("on", true)
        .add_u64("tap", tap.tap)
        .add_i64("hz", tap.hz)
        .add_u64("rateHz", tap.rate_hz)
        .str();
}

std::string wideband_off_json(std::string_view decoder)
{
    return JsonObject().add_string("decoder", decoder).add_bool("on", false).str();
}

std::string decoded_fields_json(const std::vector<rpc::DecodedField>& fields, std::size_t& room,
                                bool& cut)
{
    std::vector<std::string> out;
    for (const rpc::DecodedField& field : fields) {
        // What any field takes beside a long value.
        const std::string_view key = cut_text(field.key, 64);
        const std::size_t least = key.size() + 32;
        if (out.size() == kMostFields || room < least) {
            cut = true;
            break;
        }
        room -= least;
        JsonObject o;
        o.add_string("key", key);
        std::visit(
            [&](const auto& held) {
                using Held = std::decay_t<decltype(held)>;
                if constexpr (std::is_same_v<Held, std::int64_t>) {
                    if (held > kMostExact || held < -kMostExact) {
                        o.add_raw("value", decimal(held));
                    } else {
                        o.add_i64("value", held);
                    }
                } else if constexpr (std::is_same_v<Held, double>) {
                    o.add_double("value", held);
                } else if constexpr (std::is_same_v<Held, bool>) {
                    o.add_bool("value", held);
                } else if constexpr (std::is_same_v<Held, std::string>) {
                    const std::string_view text = cut_text(held, std::min(room, kMostTextBytes));
                    cut = cut || text.size() < held.size();
                    room -= text.size();
                    o.add_string("value", text);
                } else {
                    const std::size_t size =
                        std::min({held.size(), room / 2, kMostTextBytes / 2});
                    cut = cut || size < held.size();
                    room -= size * 2;
                    o.add_raw("value",
                              JsonObject()
                                  .add_string("hex", hex(std::span(held).first(size)))
                                  .str());
                }
            },
            field.value);
        out.push_back(o.str());
    }
    return json_list(out);
}

std::string decoded_event(std::uint32_t vrx, std::uint32_t tap, const rpc::DecodedMessage& message,
                          std::int64_t at_ns, std::uint64_t dropped_before)
{
    const std::string_view text = cut_text(message.text, kMostTextBytes);
    std::size_t room = kMostMessageBytes - text.size();
    bool cut = text.size() < message.text.size();
    const std::string fields = decoded_fields_json(message.fields, room, cut);
    JsonObject o;
    if (vrx != 0) {
        o.add_u64("vrx", vrx);
    } else {
        o.add_u64("tap", tap);
    }
    o.add_string("decoder", cut_text(message.decoder, kMostDecoderNameBytes))
        .add_string("kind", cut_text(message.kind, 64))
        .add_string("text", text)
        .add_raw("fields", fields)
        .add_u64("sequence", message.sequence)
        .add_u64("droppedBefore", dropped_before)
        .add_raw("atNs", decimal(at_ns))
        .add_raw("startSample", decimal_unsigned(message.start_sample))
        .add_raw("endSample", decimal_unsigned(message.end_sample))
        .add_u64("sampleRate", message.sample_rate);
    if (cut) {
        o.add_bool("truncated", true);
    }
    return event("decoded", o);
}

std::string wideband_event(const std::vector<Tap>& taps)
{
    std::vector<std::string> items;
    for (const Tap& tap : taps) {
        items.push_back(JsonObject()
                            .add_string("decoder", tap.decoder)
                            .add_u64("tap", tap.tap)
                            .add_i64("hz", tap.hz)
                            .add_u64("rateHz", tap.rate_hz)
                            .str());
    }
    return event("wideband", JsonObject().add_raw("items", json_list(items)));
}

std::string wideband_ended_event(const Tap& tap, std::string_view reason)
{
    return event("widebandEnded", JsonObject()
                                      .add_string("decoder", tap.decoder)
                                      .add_u64("tap", tap.tap)
                                      .add_string("reason", plain_text(reason, kMostPlainSentence)));
}

std::span<const Operation> decoders_operations() { return kOperations; }

std::unique_ptr<Part> make_decoders() { return std::make_unique<Decoders>(); }

}  // namespace revenant::gateway
