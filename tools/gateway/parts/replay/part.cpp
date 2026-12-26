#include "tools/gateway/parts/replay/part.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

// The end of the buffer moves with the clock, so while live the client is told
// of it this often and no more.
constexpr auto kLiveEvery = 1s;
constexpr auto kReplayEvery = 250ms;
// A replay that stands still for this much of the band is broken: the engine
// does not say when its graph has given up.
constexpr std::int64_t kStalledNs = 5'000'000'000;

constexpr std::string_view kLimits = "replay:limits";

constexpr Argument kSetTimeShift[] = {
    {"seconds", Kind::Number, kOptional, 0.0, kMostShiftSeconds},
    {"budgetBytes", Kind::Decimal, kOptional, kLeastShiftBytes, kMostShiftBytes}};
constexpr Argument kStartReplay[] = {{"atNs", Kind::Decimal, true, 1.0, kMostUnixNs},
                                     {"speed", Kind::Number, kOptional, 1.0, kMostReplaySpeed}};
constexpr Operation kOperations[] = {{"setTimeShift", kSetTimeShift},
                                     {"startReplay", kStartReplay, true},
                                     {"stopReplay"}};

[[nodiscard]] JsonObject limits_fields(const rpc::TimeShiftLimits& limits)
{
    return JsonObject()
        .add_double("seconds", limits.seconds)
        .add_raw("budgetBytes", decimal_unsigned(limits.budget_bytes));
}

[[nodiscard]] JsonObject fields(const rpc::TimeShiftExtent& e)
{
    JsonObject out;
    out.add_bool("available", e.available)
        .add_raw("oldestNs", decimal(e.available ? e.oldest_ns : 0))
        .add_raw("newestNs", decimal(e.available ? e.newest_ns : 0))
        .add_raw("capacitySeconds", level(e.capacity_seconds))
        .add_raw("capacityBytes", decimal_unsigned(e.capacity_bytes))
        .add_bool("replaying", e.replaying);
    if (e.replaying) {
        out.add_raw("replayNs", decimal(e.replay_ns)).add_double("speed", e.replay_speed);
    }
    out.add_raw("limits", limits_fields(e.limits).str());
    return out;
}

// `limits` with what the command names laid over it.
[[nodiscard]] rpc::TimeShiftLimits limits_from(const Command& c, rpc::TimeShiftLimits limits)
{
    if (given(c, "seconds")) {
        limits.seconds = *c.get_double("seconds");
    }
    if (const auto bytes = decimal_arg(c, "budgetBytes")) {
        limits.budget_bytes = static_cast<std::uint64_t>(*bytes);
    }
    return limits;
}

[[nodiscard]] bool same(const rpc::TimeShiftLimits& a, const rpc::TimeShiftLimits& b)
{
    return a.seconds == b.seconds && a.budget_bytes == b.budget_bytes;
}

[[nodiscard]] bool own(const Receiver& r) { return r.opened_by == "client"; }

class Replay final : public Part {
public:
    std::string_view name() const override { return "replay"; }
    std::span<const Operation> operations() const override { return replay_operations(); }

    Answer<Outcome> run(const webgate::Command& c, Bench& bench) override
    {
        return c.op == "setTimeShift" ? set_limits(c, bench) : stop(bench);
    }

    // The engine builds a second graph for a replay, which takes longer than the
    // lane has, so that is the job's. It belongs to no connection. Moving one
    // that runs is quick and is done at once, for a drag along the time line.
    Answer<Job> begin(const webgate::Command& c, Bench& bench) override
    {
        if (!bench.radio().open) {
            return refuse(code::kNoSource, "No radio is open.");
        }
        const auto held = bench.client()->timeshift(std::nullopt);
        if (!held) {
            return std::unexpected(engine_refusal(held.error()));
        }
        if (!held->available) {
            return refuse(code::kRefused, "Nothing is held to go back to yet.");
        }
        const std::int64_t at = *decimal_arg(c, "atNs");
        const double speed =
            given(c, "speed") ? *c.get_double("speed") : replaying_ ? extent_.replay_speed : 1.0;

        if (replaying_ && !ending_ && held->replaying && starting_ == 0) {
            const auto moved = bench.client()->start_timeshift_replay(at, speed);
            if (!moved) {
                return std::unexpected(engine_refusal(moved.error()));
            }
            extent_ = *moved;
            // The engine moves it a moment later and still names the old place.
            extent_.replay_ns = std::clamp(at, moved->oldest_ns, moved->newest_ns);
            extent_.replay_speed = speed;
            watch(extent_);
            tell(bench);
            return Job{[](rpc::Client&) { return Answer<std::string>(std::string()); },
                       [this](const Answer<std::string>&, Bench&) { return outcome(); }};
        }

        ++starting_;
        return Job{[at, speed](rpc::Client& client) -> Answer<std::string> {
                       if (const auto begun = client.start_timeshift_replay(at, speed); !begun) {
                           return std::unexpected(engine_refusal(begun.error()));
                       }
                       return std::string();
                   },
                   [this, turn = turn_](const Answer<std::string>& begun, Bench& b) {
                       return entered(begun, turn, b);
                   }};
    }

    void started(Bench& bench) override
    {
        forget();
        due_ = {};
        const auto now = bench.client()->timeshift(std::nullopt);
        extent_ = now.value_or(rpc::TimeShiftExtent{});
        if (now) {
            if (extent_.replaying) {
                // From a connection that was lost. The receivers were put back live.
                static_cast<void>(end(bench));
            }
            if (const auto wanted = kept_limits(bench, extent_.limits);
                wanted && !same(*wanted, extent_.limits)) {
                if (const auto set = bench.client()->timeshift(*wanted)) {
                    extent_ = *set;
                }
            }
        }
        tell(bench);
    }

    // The receivers go with the client or are opened again live by the next one,
    // so they are not brought back first.
    void leaving(Bench& bench) override
    {
        if (replaying_ || ending_ || starting_ != 0 || extent_.replaying) {
            static_cast<void>(bench.client()->stop_timeshift_replay());
        }
        forget();
    }

    void stopped() override { forget(); }

    void reset() override
    {
        forget();
        extent_ = {};
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (now < due_) {
            return;
        }
        // On by whole periods, because the ticks are not a divisor of them.
        const Clock::duration every = replaying_ ? Clock::duration(kReplayEvery) : kLiveEvery;
        due_ = std::max(due_ + every, now + every / 2);
        look(bench);
    }

    // Another centre empties the buffer, and another source has its own.
    void source_changed(Bench& bench) override
    {
        ++turn_;
        if (replaying_) {
            static_cast<void>(end(bench));
        }
        look(bench);
    }

    // One the client opens during a replay goes there too, unless it says where
    // it wants it. One that will not go stays live, and says so in `replay`.
    void commanded(Bench& bench, const webgate::Command& c, const Outcome& done) override
    {
        if (c.op == "addVrx" && replaying_ && !ending_ && done.receiver && !given(c, "replay") &&
            !done.receiver->params.timeshift_replay) {
            static_cast<void>(bench.change(done.receiver->vrx, to_replay));
        }
    }

private:
    static void to_replay(rpc::VrxParams& p) { p.timeshift_replay = true; }

    [[nodiscard]] Outcome outcome() const { return Outcome{.json = time_shift_json(shown())}; }

    // As the client sees it: a replay counts once its receivers are there.
    [[nodiscard]] rpc::TimeShiftExtent shown() const
    {
        rpc::TimeShiftExtent out = extent_;
        out.replaying = out.replaying && replaying_;
        return out;
    }

    void tell(Bench& bench) { bench.tell("timeShift", time_shift_event(shown())); }

    void forget()
    {
        ++turn_;
        starting_ = 0;
        replaying_ = ending_ = false;
        extent_.replaying = false;
    }

    [[nodiscard]] static std::optional<rpc::TimeShiftLimits> kept_limits(
        Bench& bench, const rpc::TimeShiftLimits& in_force)
    {
        const auto text = bench.kept(kLimits);
        const auto c = text ? as_args(*text) : std::nullopt;
        if (!c || check_all(*c, kSetTimeShift)) {
            return std::nullopt;
        }
        return limits_from(*c, in_force);
    }

    [[nodiscard]] Answer<Outcome> set_limits(const Command& c, Bench& bench)
    {
        const auto now = bench.client()->timeshift(std::nullopt);
        if (!now) {
            return std::unexpected(engine_refusal(now.error()));
        }
        const rpc::TimeShiftLimits wanted = limits_from(c, now->limits);
        // Given the same limits the engine would still remove the receivers of a
        // replay, so it is not asked.
        if (!same(wanted, now->limits)) {
            ++turn_;
            if (replaying_ || ending_) {
                if (auto wrong = end(bench)) {
                    return std::unexpected(std::move(*wrong));
                }
            }
            const auto set = bench.client()->timeshift(wanted);
            if (!set) {
                look(bench);
                return std::unexpected(engine_refusal(set.error()));
            }
            extent_ = *set;
        } else {
            extent_ = *now;
        }
        tell(bench);
        if (given(c, "seconds") || given(c, "budgetBytes")) {
            const std::string text = limits_fields(wanted).str();
            if (bench.kept(kLimits) != text) {
                if (const auto saved = bench.keep(kLimits, text); !saved) {
                    return refuse(code::kRefused,
                                  "It is in force now but could not be saved: " +
                                      saved.error().message);
                }
            }
        }
        return outcome();
    }

    [[nodiscard]] Answer<Outcome> stop(Bench& bench)
    {
        ++turn_;  // one that is still starting ends when it has
        if (replaying_ || ending_) {
            auto wrong = end(bench);
            tell(bench);
            if (wrong) {
                return std::unexpected(std::move(*wrong));
            }
        }
        look(bench);
        return outcome();
    }

    // The engine has begun a replay, or would not.
    [[nodiscard]] Answer<Outcome> entered(const Answer<std::string>& begun, std::uint64_t turn,
                                          Bench& bench)
    {
        starting_ -= starting_ > 0 ? 1 : 0;
        if (!begun) {
            // One whose answer came too late is found by look().
            return std::unexpected(begun.error());
        }
        if (turn != turn_) {
            if (!replaying_ && starting_ == 0) {
                static_cast<void>(end(bench));
            }
            return refuse(code::kRefused, "The replay was ended before it began.");
        }
        if (!replaying_) {
            replaying_ = true;
            center_hz_ = bench.radio().center_hz;
            if (auto wrong = go(bench)) {
                static_cast<void>(end(bench));
                tell(bench);
                return std::unexpected(std::move(*wrong));
            }
        }
        if (const auto now = bench.client()->timeshift(std::nullopt)) {
            extent_ = *now;
        }
        if (!extent_.replaying) {
            static_cast<void>(end(bench));
            tell(bench);
            return refuse(code::kRefused, "The replay ended as it began.");
        }
        watch(extent_);
        due_ = {};
        tell(bench);
        return outcome();
    }

    [[nodiscard]] static std::vector<std::uint32_t> own_receivers(Bench& bench, bool on_replay)
    {
        std::vector<std::uint32_t> out;
        for (const auto& placed : bench.all()) {
            if (own(*placed.receiver) && placed.receiver->params.timeshift_replay == on_replay) {
                out.push_back(placed.receiver->vrx);
            }
        }
        return out;
    }

    // Every receiver of the client's to the replay, or why one will not go: half
    // of them in the past and half in the present would sound together.
    [[nodiscard]] std::optional<Refusal> go(Bench& bench)
    {
        for (const std::uint32_t vrx : own_receivers(bench, false)) {
            const auto moved = bench.change(vrx, to_replay);
            if (!moved && moved.error().code != code::kGone) {
                return Refusal{moved.error().code,
                               "A receiver could not move to the replay: " +
                                   moved.error().message};
            }
        }
        return std::nullopt;
    }

    // The receivers to live, then the replay ends. When the engine does not
    // answer, look() goes on with it.
    [[nodiscard]] std::optional<Refusal> end(Bench& bench)
    {
        ending_ = true;
        for (const std::uint32_t vrx : own_receivers(bench, true)) {
            // A retune moves only what is live, so its offset is still counted
            // from the centre the replay began at.
            const std::int64_t moved_hz =
                replaying_ ? center_hz_ - bench.radio().center_hz : 0;
            const auto live = bench.change(vrx, [moved_hz](rpc::VrxParams& p) {
                p.timeshift_replay = false;
                p.center += moved_hz;
            });
            if (live || live.error().code == code::kGone) {
                continue;
            }
            if (live.error().code == code::kTimeout || live.error().code == code::kNoEngine) {
                return live.error();
            }
            static_cast<void>(bench.close(
                vrx, "engine", "It could not return to live: " + live.error().message));
        }
        if (const auto stopped = bench.client()->stop_timeshift_replay(); !stopped) {
            return engine_refusal(stopped.error());
        }
        replaying_ = ending_ = false;
        extent_.replaying = false;
        return std::nullopt;
    }

    // Asks how it stands, and ends a replay that is over, broken or nobody's.
    void look(Bench& bench)
    {
        const auto now = bench.client()->timeshift(std::nullopt);
        if (!now) {
            return;
        }
        extent_ = *now;
        const bool strange = !replaying_ && extent_.replaying && starting_ == 0;
        const bool over = replaying_ && !extent_.replaying;
        if (ending_ || strange || over || (replaying_ && stalled(extent_))) {
            static_cast<void>(end(bench));
        }
        tell(bench);
    }

    void watch(const rpc::TimeShiftExtent& e)
    {
        seen_ns_ = e.replay_ns;
        seen_at_ns_ = e.newest_ns;
    }

    [[nodiscard]] bool stalled(const rpc::TimeShiftExtent& e)
    {
        if (e.replay_ns != seen_ns_ || !e.available) {
            watch(e);
            return false;
        }
        return e.newest_ns - seen_at_ns_ > kStalledNs;
    }

    rpc::TimeShiftExtent extent_;
    Clock::time_point due_{};
    // The client's receivers are on a replay, and it is being brought to its
    // end.
    bool replaying_ = false;
    bool ending_ = false;
    // Jobs that have not come back.
    int starting_ = 0;
    // Another one means a replay asked for under the last is not wanted now.
    std::uint64_t turn_ = 0;
    std::int64_t center_hz_ = 0;
    // Where the replay was when it last moved, and the end of the buffer then.
    std::int64_t seen_ns_ = 0;
    std::int64_t seen_at_ns_ = 0;
};

}  // namespace

std::span<const Operation> replay_operations() { return kOperations; }

std::unique_ptr<Part> make_replay() { return std::make_unique<Replay>(); }

std::string time_shift_json(const rpc::TimeShiftExtent& extent) { return fields(extent).str(); }

std::string time_shift_event(const rpc::TimeShiftExtent& extent)
{
    return event("timeShift", fields(extent));
}

}  // namespace revenant::gateway
