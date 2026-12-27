#include "tools/gateway/parts/voice/part.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <format>
#include <map>
#include <set>
#include <utility>

#include "tools/gateway/parts/voice/aliases.h"
#include "tools/gateway/parts/voice/call_rows.h"
#include "tools/gateway/parts/voice/rules.h"
#include "tools/webgate/dv_feed.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kFollowersKept = "voice:maxFollowers";

constexpr auto kTellCalls = 500ms;
constexpr auto kTrunkPoll = 1s;
// An engine that refuses the question is older than it.
constexpr auto kTrunkRefusedPoll = 10s;
// The engine stops listening for speech ten seconds after it was last asked to.
constexpr auto kListenAgain = 4s;
constexpr auto kOpenAgain = 10s;
// The lane has others to serve, and the next pass is half a second away.
constexpr std::size_t kMostOpenedAtOnce = 4;
constexpr std::size_t kMostDismissed = 256;
constexpr std::size_t kMostRefused = 256;

constexpr Argument kSwitch[] = {kOn};
constexpr Argument kTrunkFollow[] = {
    kVrx, kOn, {"maxFollowers", Kind::Whole, kOptional, webgate::kMinFollowers,
                webgate::kMaxFollowers}};
constexpr Argument kSetTrunkRules[] = {
    {"allow", Kind::Label, kOptional, 0, static_cast<double>(kMostRuleBytes)},
    {"deny", Kind::Label, kOptional, 0, static_cast<double>(kMostRuleBytes)},
    {"priority", Kind::Label, kOptional, 0, static_cast<double>(kMostRuleBytes)},
    {"solo", Kind::Any, kOptional}};
constexpr Argument kSetTrunkAliases[] = {
    {"items", Kind::List, kOptional, 0, static_cast<double>(kMostAliases)}};

[[nodiscard]] std::optional<Refusal> check_rules(const Command& c)
{
    for (const std::string_view key : {"allow", "deny", "priority"}) {
        if (given(c, key) && rule_count(*c.get_string(key)) > kMostRules) {
            return bad(std::format("{} must have at most {} entries.", key, kMostRules));
        }
    }
    if (given(c, "solo")) {
        const Argument solo{"solo", Kind::Whole, true, 0, kId};
        return check(c, solo);
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_aliases(const Command& c)
{
    if (!given(c, "items")) {
        return std::nullopt;
    }
    const auto table = read_aliases(c);
    return table ? std::nullopt : std::optional(table.error());
}

constexpr Operation kOperations[] = {
    {"autoDv", kSwitch},
    {"autoVoice", kSwitch},
    {"trunkFollow", kTrunkFollow},
    {"setTrunkRules", kSetTrunkRules, false, check_rules},
    {"setTrunkAliases", kSetTrunkAliases, false, check_aliases},
    {"clearCalls"},
};

// The decoders the desktop reads calls from in each mode. M17 is received on
// p25p1.
[[nodiscard]] std::vector<std::string> call_decoders(rpc::Demod mode)
{
    switch (mode) {
    case rpc::Demod::P25p1:
        return {"p25p1", "m17"};
    case rpc::Demod::Dmr:
        return {"dmr"};
    case rpc::Demod::Dstar:
        return {"dstar"};
    default:
        return {};
    }
}

[[nodiscard]] std::int64_t computer_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void remember_hz(std::vector<double>& list, double hz)
{
    if (list.size() >= kMostDismissed) {
        list.erase(list.begin());
    }
    list.push_back(hz);
}

class Voice final : public Part {
public:
    explicit Voice(VoiceConfig config) : config_(std::move(config))
    {
        if (!config_.wall_ms) {
            config_.wall_ms = computer_ms;
        }
    }

    std::string_view name() const override { return "voice"; }
    std::span<const Operation> operations() const override { return voice_operations(); }

    Answer<Outcome> run(const Command& c, Bench& bench) override
    {
        if (c.op == "autoDv") {
            return auto_dv(*c.get_bool("on"), bench);
        }
        if (c.op == "autoVoice") {
            auto_voice(*c.get_bool("on"), bench);
            return Outcome{.json = JsonObject().add_bool("on", auto_voice_).str()};
        }
        if (c.op == "trunkFollow") {
            return trunk_follow(c, bench);
        }
        if (c.op == "setTrunkRules") {
            return set_rules(c, bench);
        }
        if (c.op == "setTrunkAliases") {
            return set_aliases(c, bench);
        }
        if (c.op == "clearCalls") {
            log_.clear();
            calls_.start_over();
            groups_.start_over();
            tell_calls(bench);
            return Outcome{};
        }
        return Part::run(c, bench);
    }

    void started(Bench& bench) override
    {
        const auto solo = rules_.solo;
        rules_ = rules_in_force(bench);
        rules_.solo = solo;
        aliases_ = aliases_in_force(bench);
        max_followers_ = followers_in_force(bench);

        feed(bench);
        if (holding_) {
            holding_ = bench.client()->set_plugin_receivers(false).has_value();
        }
        tell_dv(bench);
        if (follow_) {
            follow_again(bench);
        } else {
            tell_trunk(bench);
        }
        // Whole, for a client that may have been told nothing of them.
        calls_.start_over();
        groups_.start_over();
        tell_calls(bench);
    }

    void leaving(Bench& bench) override
    {
        if (follow_) {
            static_cast<void>(bench.client()->set_trunk_follow(followed_, false, 0));
        }
        if (std::exchange(holding_, false)) {
            static_cast<void>(bench.client()->set_plugin_receivers(true));
        }
    }

    void stopped() override
    {
        feeding_.clear();
        followed_ = 0;
        refused_.clear();
        next_poll_ = next_listen_ = {};
    }

    void reset() override
    {
        auto_dv_ = auto_voice_ = holding_ = plugins_refused_ = false;
        follow_.reset();
        trunk_ = {};
        rules_ = {};
        aliases_ = {};
        spawned_.clear();
        dv_dismissed_.clear();
        voice_dismissed_.clear();
        // Emptied and not made anew, so that no row ever gets an old row's id.
        log_.clear();
        calls_.start_over();
        groups_.start_over();
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        now_ = now;
        if (auto_voice_ && bench.radio().open && now >= next_listen_) {
            next_listen_ = now + kListenAgain;
            // For what it turns on, not for its answer: that comes to
            // detections() with the next list.
            static_cast<void>(bench.client()->detections(0.0, 0.0, true));
        }
        if (follow_ && now >= next_poll_) {
            poll(bench);
        }
        if (now >= next_calls_) {
            next_calls_ = now + kTellCalls;
            // Silence ends a call as well as its terminator does.
            if (log_.expire(config_.wall_ms()) || dirty_) {
                tell_calls(bench);
            }
        }
    }

    void receivers_changed(Bench& bench) override
    {
        feed(bench);
        if (!follow_) {
            return;
        }
        const auto control = bench.receiver(follow_->vrx);
        if (control && control->engine != followed_) {
            follow_again(bench);
        }
    }

    void receiver_gone(Bench& bench, std::uint32_t vrx, std::string_view) override
    {
        spawned_.erase(vrx);
        feeding_.erase(vrx);
        if (follow_ && follow_->vrx == vrx) {
            // The engine has seen it go too.
            stop_following(bench, "The receiver on the control channel is gone.");
        }
    }

    void commanded(Bench&, const Command& c, const Outcome& outcome) override
    {
        if (c.op == "removeVrx" && outcome.receiver) {
            // "Not that frequency", or the next pass would open it again.
            const auto hz = static_cast<double>(outcome.receiver->hz);
            if (auto_dv_) {
                remember_hz(dv_dismissed_, hz);
            }
            if (auto_voice_) {
                remember_hz(voice_dismissed_, hz);
            }
        } else if (c.op == "tune" || c.op == "setMode" || c.op == "setBandwidth" ||
                   c.op == "setEdges") {
            // What the client has put its hand to is the client's.
            if (const auto vrx = c.get_i64("vrx")) {
                spawned_.erase(static_cast<std::uint32_t>(*vrx));
            }
        } else if (c.op == "setPluginReceivers") {
            // The client's own word on it, which Auto DV must not undo.
            if (const auto allowed = c.get_bool("allowed")) {
                plugins_refused_ = !*allowed;
                holding_ = false;
            }
        }
    }

    bool wants_detections() const override { return auto_dv_ || auto_voice_; }

    void detections(Bench& bench, const rpc::DetectionList& list, std::uint64_t) override
    {
        if (!bench.radio().open) {
            return;
        }
        std::erase_if(refused_, [&](const Refused& r) { return now_ >= r.until; });
        std::size_t tried = 0;
        if (auto_dv_) {
            const auto pass = webgate::plan_auto_dv(list.detections, placed(bench), spawned_,
                                                    covered(dv_dismissed_), std::nullopt);
            for (const std::uint64_t vrx : pass.retire) {
                if (bench.close(static_cast<std::uint32_t>(vrx), "callEnded",
                                "It is on a control channel, which carries no voice.")) {
                    spawned_.erase(vrx);
                }
            }
            for (const ui::DvSpawn& spawn : pass.open) {
                if (tried++ >= kMostOpenedAtOnce) {
                    break;
                }
                if (const auto vrx = open(bench, spawn.demod, spawn.centre_hz)) {
                    spawned_.insert(*vrx);
                }
            }
        }
        if (auto_voice_) {
            // Second, so that a receiver from above covers its frequency.
            for (const ui::VoiceSpawn& spawn : webgate::plan_auto_voice(
                     list.detections, placed(bench), covered(voice_dismissed_))) {
                if (tried++ >= kMostOpenedAtOnce) {
                    break;
                }
                static_cast<void>(open(bench, spawn.demod, spawn.centre_hz));
            }
        }
    }

    void decoded(Bench& bench, std::uint32_t vrx, const rpc::DecodedMessage& message,
                 std::int64_t arrived_unix_ns) override
    {
        const auto from = bench.receiver(vrx);
        if (!from || !ui::is_call_decoder(message.decoder)) {
            return;
        }
        for (ui::CallFrame& frame :
             ui::call_frames(message, arrived_unix_ns / 1'000'000, from->receiver->hz,
                             from->receiver->opened_by)) {
            // The engine's number changes under a receiver.
            frame.vrx = vrx;
            if (follow_ && follow_->vrx == vrx && !frame.system.empty()) {
                trunk_.system = frame.system;
            }
            log_.apply(frame);
            dirty_ = true;
        }
    }

private:
    struct Refused {
        double hz = 0.0;
        Clock::time_point until;
    };

    // ---- Receivers

    [[nodiscard]] static std::vector<webgate::PlacedReceiver> placed(const Bench& bench)
    {
        std::vector<webgate::PlacedReceiver> out;
        for (const Bench::Placed& p : bench.all()) {
            out.push_back({p.receiver->vrx, static_cast<double>(p.receiver->hz)});
        }
        return out;
    }

    // Where nothing is to be opened besides where a receiver is.
    [[nodiscard]] std::vector<double> covered(std::vector<double> dismissed) const
    {
        for (const Refused& r : refused_) {
            dismissed.push_back(r.hz);
        }
        return dismissed;
    }

    std::optional<std::uint32_t> open(Bench& bench, rpc::Demod mode, double hz)
    {
        rpc::VrxParams params;
        params.demod = mode;
        params.bandwidth = 0;
        const auto opened = bench.open(params, std::llround(hz));
        if (!opened) {
            if (refused_.size() < kMostRefused) {
                refused_.push_back({hz, now_ + kOpenAgain});
            }
            return std::nullopt;
        }
        return opened->vrx;
    }

    // The decoders behind the call log, on every receiver whose mode has any,
    // whoever opened it. One that is refused is asked for again when the
    // receiver's mode changes.
    void feed(Bench& bench)
    {
        std::map<std::uint32_t, rpc::Demod> now;
        for (const Bench::Placed& p : bench.all()) {
            now.emplace(p.receiver->vrx, p.receiver->params.demod);
        }
        std::erase_if(feeding_, [&](const auto& entry) { return !now.contains(entry.first); });
        for (const auto& [vrx, mode] : now) {
            const auto before = feeding_.find(vrx);
            if (before != feeding_.end() && before->second == mode) {
                continue;
            }
            const auto wanted = call_decoders(mode);
            for (const std::string& decoder : bench.wanted_decoders(name(), vrx)) {
                if (std::ranges::find(wanted, decoder) == wanted.end()) {
                    static_cast<void>(bench.want_decoder(name(), vrx, decoder, false));
                }
            }
            for (const std::string& decoder : wanted) {
                static_cast<void>(bench.want_decoder(name(), vrx, decoder, true));
            }
            feeding_[vrx] = mode;
        }
    }

    // ---- The switches

    [[nodiscard]] Answer<Outcome> auto_dv(bool on, Bench& bench)
    {
        if (on != auto_dv_) {
            if (on) {
                if (follow_) {
                    if (const auto off = bench.client()->set_trunk_follow(followed_, false, 0);
                        !off) {
                        return std::unexpected(engine_refusal(off.error()));
                    }
                }
                // On, no plugin opens receivers, so that no channel gets two. An
                // engine older than the call refuses it, and Auto DV runs beside
                // the plugins.
                holding_ = !plugins_refused_ &&
                           bench.client()->set_plugin_receivers(false).has_value();
                auto_dv_ = true;
                dv_dismissed_.clear();
                if (follow_) {
                    stop_following(bench, {});
                }
            } else {
                if (auto wrong = let_plugins(bench)) {
                    return std::unexpected(std::move(*wrong));
                }
                auto_dv_ = false;
            }
            tell_dv(bench);
        }
        return Outcome{.json = auto_dv_reply(auto_dv_, follow_)};
    }

    void auto_voice(bool on, Bench& bench)
    {
        if (on == auto_voice_) {
            return;
        }
        auto_voice_ = on;
        voice_dismissed_.clear();
        next_listen_ = {};
        tell_dv(bench);
    }

    [[nodiscard]] std::optional<Refusal> let_plugins(Bench& bench)
    {
        if (holding_) {
            if (const auto let = bench.client()->set_plugin_receivers(true); !let) {
                return engine_refusal(let.error());
            }
            holding_ = false;
        }
        return std::nullopt;
    }

    [[nodiscard]] Answer<Outcome> trunk_follow(const Command& c, Bench& bench)
    {
        const auto vrx = static_cast<std::uint32_t>(*c.get_i64("vrx"));
        const bool on = *c.get_bool("on");
        const std::uint32_t most = given(c, "maxFollowers")
                                       ? static_cast<std::uint32_t>(*c.get_i64("maxFollowers"))
                                       : max_followers_;
        if (on) {
            if (auto wrong = start_following({vrx, most}, bench)) {
                return std::unexpected(std::move(*wrong));
            }
        } else if (follow_) {
            if (const auto off = bench.client()->set_trunk_follow(followed_, false, 0); !off) {
                return std::unexpected(engine_refusal(off.error()));
            }
        }
        if (given(c, "maxFollowers")) {
            max_followers_ = most;
            // Not saved is no reason to say the following failed.
            static_cast<void>(bench.keep(kFollowersKept, std::to_string(most)));
        }
        if (!on) {
            stop_following(bench, {});
        }
        tell_dv(bench);
        return Outcome{.json = trunk_follow_reply(vrx, on, most, auto_dv_)};
    }

    [[nodiscard]] std::optional<Refusal> start_following(const Follow& wanted, Bench& bench)
    {
        const auto control = bench.receiver(wanted.vrx);
        if (!control) {
            return Refusal{code::kGone, "That receiver is gone."};
        }
        if (control->receiver->params.demod != rpc::Demod::P25p1) {
            return Refusal{code::kRefused,
                           "Following needs a receiver in p25p1 on the control channel."};
        }
        // Asked again, the engine would drop the calls it is on.
        if (follow_ == wanted && followed_ == control->engine) {
            return std::nullopt;
        }
        // The hold is on the follower's receivers too.
        const bool held = holding_;
        if (auto wrong = let_plugins(bench)) {
            return wrong;
        }
        if (const auto done = ask_to_follow(wanted, control->engine, bench); !done) {
            if (held) {
                holding_ = bench.client()->set_plugin_receivers(false).has_value();
            }
            return engine_refusal(done.error());
        }
        auto_dv_ = false;
        spawned_.erase(wanted.vrx);
        follow_ = wanted;
        followed(control->engine);
        tell_trunk(bench);
        return std::nullopt;
    }

    // The rules first, so that the first grant is judged by them.
    [[nodiscard]] Status ask_to_follow(const Follow& wanted, std::uint64_t engine, Bench& bench)
    {
        if (auto set = bench.client()->set_trunk_rules(engine_rules(rules_)); !set) {
            return set;
        }
        return bench.client()->set_trunk_follow(engine, true, wanted.max_followers);
    }

    void followed(std::uint64_t engine)
    {
        followed_ = engine;
        trunk_ = {.on = true, .vrx = follow_->vrx, .max_followers = follow_->max_followers};
        next_poll_ = now_ + kTrunkPoll;
    }

    // On an engine that is new, or a receiver that has another number.
    void follow_again(Bench& bench)
    {
        const auto control = bench.receiver(follow_->vrx);
        if (!control) {
            stop_following(bench, "The receiver on the control channel is gone.");
            return;
        }
        if (control->receiver->params.demod != rpc::Demod::P25p1) {
            static_cast<void>(bench.client()->set_trunk_follow(control->engine, false, 0));
            stop_following(bench, "The receiver on the control channel is no longer in p25p1.");
            return;
        }
        if (const auto done = ask_to_follow(*follow_, control->engine, bench); !done) {
            stop_following(bench, {}, engine_sentence(done.error()));
            return;
        }
        followed(control->engine);
        tell_trunk(bench);
    }

    // It has stopped in the engine already.
    void stop_following(Bench& bench, std::string note, std::string fault = {})
    {
        follow_.reset();
        followed_ = 0;
        rules_.solo.reset();
        trunk_ = {.note = std::move(note), .fault = std::move(fault)};
        tell_trunk(bench);
        tell_dv(bench);
    }

    void poll(Bench& bench)
    {
        next_poll_ = now_ + kTrunkPoll;
        auto status = bench.client()->trunk_status();
        if (!status) {
            if (!rpc::timed_out(status.error())) {
                next_poll_ = now_ + kTrunkRefusedPoll;
            }
            trunk_.fault = engine_sentence(status.error());
            tell_trunk(bench);
            return;
        }
        status->note = engine_sentence(status->note, "The engine stopped following.");
        if (!status->enabled) {
            stop_following(bench, std::move(status->note));
            return;
        }
        // Compared each time and not sent once, as the desktop does, so what
        // another program changed is put back.
        const rpc::TrunkRuleSet wanted = engine_rules(rules_);
        if (!webgate::same_trunk_rules(status->rules, wanted)) {
            static_cast<void>(bench.client()->set_trunk_rules(wanted));
        }
        if (status->max_followers != follow_->max_followers) {
            static_cast<void>(
                bench.client()->set_trunk_follow(followed_, true, follow_->max_followers));
        }
        trunk_.tsbks = status->tsbks;
        trunk_.grants = status->grants;
        trunk_.note = std::move(status->note);
        trunk_.fault.clear();
        trunk_.calls = std::move(status->calls);
        for (rpc::TrunkCallInfo& call : trunk_.calls) {
            call.vrx = bench.vrx_of(call.vrx).value_or(0);
        }
        tell_trunk(bench);
    }

    // ---- What is set

    [[nodiscard]] Answer<Outcome> set_rules(const Command& c, Bench& bench)
    {
        TrunkRules wanted = rules_;
        const auto take = [&](std::string_view key, std::string& text) {
            if (given(c, key)) {
                text = *c.get_string(key);
            }
        };
        take("allow", wanted.allow);
        take("deny", wanted.deny);
        take("priority", wanted.priority);
        if (given(c, "solo")) {
            wanted.solo = static_cast<std::uint32_t>(*c.get_i64("solo"));
        } else if (value_of(c, "solo")) {
            wanted.solo.reset();
        }
        if (wanted != rules_) {
            if (follow_) {
                if (const auto set = bench.client()->set_trunk_rules(engine_rules(wanted)); !set) {
                    return std::unexpected(engine_refusal(set.error()));
                }
            }
            if (kept_rules(wanted) != kept_rules(rules_)) {
                // The next poll gives the engine the old ones back.
                if (const auto kept = bench.keep(kRulesKept, kept_rules(wanted)); !kept) {
                    return std::unexpected(unsaved_refusal(kept.error()));
                }
            }
            rules_ = std::move(wanted);
            tell_trunk_soon(bench);
        }
        return Outcome{.json = rules_reply(rules_)};
    }

    [[nodiscard]] Answer<Outcome> set_aliases(const Command& c, Bench& bench)
    {
        if (given(c, "items")) {
            auto wanted = read_aliases(c);
            if (!wanted) {
                return std::unexpected(wanted.error());
            }
            if (const auto kept = bench.keep(kAliasesKept, wanted->json()); !kept) {
                return std::unexpected(unsaved_refusal(kept.error()));
            }
            if (*wanted != aliases_) {
                aliases_ = std::move(*wanted);
                dirty_ = true;
                tell_trunk_soon(bench);
            }
        }
        return Outcome{.json = aliases_.json()};
    }

    [[nodiscard]] static std::uint32_t followers_in_force(const Bench& bench)
    {
        if (const auto own = bench.kept(kFollowersKept)) {
            std::int64_t count = 0;
            const auto [end, error] =
                std::from_chars(own->data(), own->data() + own->size(), count);
            if (error == std::errc() && end == own->data() + own->size()) {
                return webgate::clamp_followers(count);
            }
        }
        return webgate::clamp_followers(webgate::read_desktop_settings(bench.desktop().settings)
                                            .trunk_max_followers.value_or(
                                                webgate::kDefaultMaxFollowers));
    }

    // ---- What the client is told

    void tell_dv(Bench& bench)
    {
        bench.tell("dv", dv_event(auto_dv_, auto_voice_, follow_, max_followers_));
    }

    // With a following on, the poll has the next word, so that there is one a
    // second at most.
    void tell_trunk_soon(Bench& bench)
    {
        if (!follow_) {
            tell_trunk(bench);
        }
    }

    void tell_trunk(Bench& bench)
    {
        if (!follow_) {
            trunk_.max_followers = max_followers_;
        }
        const bool same = std::exchange(told_rules_, rules_) == rules_;
        bench.tell("trunk", trunk_event(trunk_, aliases_, &rules_),
                   same ? std::optional(trunk_event(trunk_, aliases_, nullptr)) : std::nullopt);
    }

    void tell_calls(Bench& bench)
    {
        dirty_ = false;
        if (auto now = calls_.tell("calls", log_.calls(), aliases_)) {
            bench.tell("calls", std::move(now->whole), std::move(now->change));
        }
        if (auto now = groups_.tell("talkgroups", log_.groups(), aliases_)) {
            bench.tell("talkgroups", std::move(now->whole), std::move(now->change));
        }
    }

    VoiceConfig config_;
    Clock::time_point now_{};

    bool auto_dv_ = false;
    bool auto_voice_ = false;
    // Auto DV keeps the plugins from opening receivers, and undoes only that.
    bool holding_ = false;
    bool plugins_refused_ = false;
    // Auto DV's own, by vrx.
    std::set<std::uint64_t> spawned_;
    std::vector<double> dv_dismissed_;
    std::vector<double> voice_dismissed_;
    std::vector<Refused> refused_;
    Clock::time_point next_listen_{};

    std::optional<Follow> follow_;
    // The engine's number for its receiver.
    std::uint64_t followed_ = 0;
    std::uint32_t max_followers_ = webgate::kDefaultMaxFollowers;
    TrunkState trunk_;
    TrunkRules rules_;
    std::optional<TrunkRules> told_rules_;
    AliasTable aliases_;
    Clock::time_point next_poll_{};

    std::map<std::uint32_t, rpc::Demod> feeding_;
    ui::CallLog log_;
    CallRows calls_;
    CallRows groups_;
    bool dirty_ = false;
    Clock::time_point next_calls_{};
};

}  // namespace

std::span<const Operation> voice_operations() { return kOperations; }

std::unique_ptr<Part> make_voice(VoiceConfig config)
{
    return std::make_unique<Voice>(std::move(config));
}

}  // namespace revenant::gateway
