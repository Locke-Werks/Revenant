#include "tools/gateway/parts/tuning/part.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <string_view>
#include <utility>

#include "models/receiver_tuning.h"
#include "tools/gateway/commands.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

// How often a client is told what the tracking does.
constexpr auto kAftEvery = 250ms;

constexpr Argument kSwitch[] = {kVrx, kOn};
constexpr Operation kOperations[] = {
    {"setAft", kSwitch},
    {"setAutoFilter", kSwitch},
};

[[nodiscard]] std::string_view state_name(ui::AftState state)
{
    switch (state) {
    case ui::AftState::Off:
        return "off";
    case ui::AftState::NoRule:
        return "noRule";
    case ui::AftState::Yielding:
        return "yielding";
    case ui::AftState::NoSignal:
        return "noSignal";
    case ui::AftState::Acquiring:
        return "acquiring";
    case ui::AftState::KeyUp:
        return "keyUp";
    case ui::AftState::Averaging:
        return "averaging";
    case ui::AftState::Jumped:
        return "jumped";
    case ui::AftState::Locked:
        return "locked";
    case ui::AftState::Correcting:
        return "correcting";
    }
    return "off";
}

[[nodiscard]] std::string_view state_name(ui::AutoFilterOutcome outcome)
{
    switch (outcome) {
    case ui::AutoFilterOutcome::Idle:
        return "idle";
    case ui::AutoFilterOutcome::Fitted:
        return "fitted";
    case ui::AutoFilterOutcome::Unchanged:
        return "unchanged";
    case ui::AutoFilterOutcome::Waiting:
        return "waiting";
    case ui::AutoFilterOutcome::NoRule:
        return "noRule";
    case ui::AutoFilterOutcome::NoSignal:
        return "noSignal";
    case ui::AutoFilterOutcome::Ambiguous:
        return "ambiguous";
    case ui::AutoFilterOutcome::Dragging:
        return "dragging";
    }
    return "idle";
}

// The fit counts in int. A client may ask for edges past that, which no channel
// reaches.
[[nodiscard]] int as_int(std::int64_t hz)
{
    return static_cast<int>(std::clamp<std::int64_t>(hz, -1'000'000'000, 1'000'000'000));
}

[[nodiscard]] ui::TunedReceiver tuned(const Receiver& r)
{
    const Edges asked = asked_edges(r.params, r.placement);
    ui::TunedReceiver out;
    out.mode = mode_name(r.params.demod);
    // What the engine said after the last change, so it is confirmed.
    out.centre_hz = static_cast<double>(r.hz);
    out.low_hz = as_int(asked.low);
    out.high_hz = as_int(asked.high);
    out.granted_low_hz = as_int(r.placement.granted_low);
    out.granted_high_hz = as_int(r.placement.granted_high);
    out.edge_limit_hz = as_int(edge_limit(r.placement));
    return out;
}

[[nodiscard]] std::string aft_key(std::uint32_t vrx) { return std::format("aft:{}", vrx); }

class Tuning final : public Part {
public:
    explicit Tuning(TuningOptions options) : options_(std::move(options)) {}

    std::string_view name() const override { return "tuning"; }
    std::span<const Operation> operations() const override { return tuning_operations(); }

    Answer<Outcome> run(const webgate::Command& command, Bench& bench) override
    {
        const auto vrx = static_cast<std::uint32_t>(*command.get_i64("vrx"));
        const bool on = *command.get_bool("on");
        if (!bench.receiver(vrx)) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        Loops& loops = held_[vrx];
        if (command.op == "setAft") {
            loops.aft_news = loops.aft.set_enabled(on) || loops.aft_news;
        } else {
            static_cast<void>(loops.filter.set_enabled(on));
        }
        settle(bench, vrx);
        const auto placed = bench.receiver(vrx);
        if (!placed) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        return Outcome{.receiver = *placed->receiver};
    }

    // The receivers are the same ones on another engine, and what was on is on.
    void started(Bench& bench) override
    {
        std::erase_if(held_, [&](const auto& entry) { return !bench.receiver(entry.first); });
        for (auto& [vrx, loops] : held_) {
            loops.aft_told.reset();
            loops.aft_news = true;
            mark(bench, vrx, loops);
            tell(bench, vrx, loops);
        }
    }

    void stopped() override
    {
        for (auto& [vrx, loops] : held_) {
            loops.aft.engine_gone();
            loops.filter.measure_again();
        }
    }

    void reset() override { held_.clear(); }

    void tick(Bench& bench, Clock::time_point) override
    {
        for (auto& [vrx, loops] : held_) {
            tell(bench, vrx, loops);
        }
    }

    void receiver_gone(Bench& bench, std::uint32_t vrx, std::string_view) override
    {
        if (held_.erase(vrx) != 0) {
            bench.want_passband(name(), vrx, false);
            bench.untell(aft_key(vrx));
        }
    }

    // The client's hand on the receiver, which wins: the tracking holds a while
    // and a fit still measuring is dropped. The same commands as in the
    // desktop's ui/models/receiver_link.cpp, whether or not they changed
    // anything. The gateway's own changes do not come here.
    void commanded(Bench& bench, const webgate::Command& command, const Outcome&) override
    {
        const bool filter = command.op == "setEdges" || command.op == "setBandwidth";
        if (!filter && command.op != "tune" && command.op != "setMode") {
            return;
        }
        const auto it = held_.find(static_cast<std::uint32_t>(*command.get_i64("vrx")));
        if (it == held_.end()) {
            return;
        }
        auto& [vrx, loops] = *it;
        const auto placed = bench.receiver(vrx);
        if (!placed) {
            return;
        }
        loops.aft.operator_tuned(seconds());
        loops.aft_news = true;
        const ui::TunedReceiver now = tuned(*placed->receiver);
        static_cast<void>(loops.filter.cancel(
            filter ? ui::AutoFilterOutcome::Dragging : ui::AutoFilterOutcome::Idle, now.low_hz,
            now.high_hz));
        tell(bench, vrx, loops);
    }

    void passband(Bench& bench, std::uint32_t vrx, const rpc::PassbandFrame& frame,
                  std::int64_t source_center_hz) override
    {
        const auto it = held_.find(vrx);
        const auto placed = bench.receiver(vrx);
        if (it == held_.end() || !placed) {
            return;
        }
        Loops& loops = it->second;
        const auto source = static_cast<double>(source_center_hz);

        const ui::AftDriver::Result aft =
            loops.aft.take(frame, source, tuned(*placed->receiver), seconds());
        loops.aft_news = aft.changed || loops.aft_news;
        tell(bench, vrx, loops);
        if (aft.move_to_hz && move(bench, vrx, *placed->receiver, *aft.move_to_hz)) {
            // This frame was measured around the centre it has just left, and so
            // may the next few be.
            loops.filter.measure_again();
            return;
        }
        fit(bench, vrx, loops, frame, source);
    }

private:
    struct Loops {
        ui::AftDriver aft;
        ui::AutoFilterDriver filter;

        // Something about the tracking has not been told yet, and when the last
        // was.
        bool aft_news = false;
        std::optional<Clock::time_point> aft_told;
    };

    [[nodiscard]] double seconds() const
    {
        return std::chrono::duration<double>(options_.now().time_since_epoch()).count();
    }

    static void mark(Bench& bench, std::uint32_t vrx, const Loops& loops)
    {
        bench.mark(vrx, [&](Receiver& r) {
            r.aft = loops.aft.enabled();
            r.auto_filter = loops.filter.enabled();
        });
        bench.want_passband("tuning", vrx, loops.aft.enabled() || loops.filter.enabled());
    }

    // After a switch.
    void settle(Bench& bench, std::uint32_t vrx)
    {
        Loops& loops = held_.at(vrx);
        mark(bench, vrx, loops);
        if (!loops.aft.enabled()) {
            loops.aft_news = false;
            loops.aft_told.reset();
            bench.untell(aft_key(vrx));
        }
        if (!loops.aft.enabled() && !loops.filter.enabled()) {
            held_.erase(vrx);
            return;
        }
        tell(bench, vrx, loops);
    }

    void tell(Bench& bench, std::uint32_t vrx, Loops& loops)
    {
        if (!loops.aft_news || !loops.aft.enabled()) {
            return;
        }
        const auto placed = bench.receiver(vrx);
        const auto now = options_.now();
        if (!placed || (loops.aft_told && now - *loops.aft_told < kAftEvery)) {
            return;
        }
        loops.aft_news = false;
        loops.aft_told = now;

        // Said from the mode, because a receiver with nothing to aim at may
        // have no frames to say it from.
        const ui::AftStep& last = loops.aft.last();
        const bool no_rule = ui::aft_rule_for(mode_name(placed->receiver->params.demod)) ==
                             ui::AftRule::Hold;
        bench.tell(aft_key(vrx),
                   aft_event(vrx, no_rule ? ui::AftState::NoRule : last.state,
                             last.have_error && !no_rule ? std::optional(last.error_hz)
                                                         : std::nullopt));
    }

    // Whether the receiver moved. One the engine refuses is tried again at the
    // loop's own pace, twice a second at most.
    static bool move(Bench& bench, std::uint32_t vrx, const Receiver& r, double to_hz)
    {
        const std::int64_t by = std::llround(to_hz) - r.hz;
        return by != 0 &&
               bench.change(vrx, [by](rpc::VrxParams& p) { p.center += by; }).has_value();
    }

    void fit(Bench& bench, std::uint32_t vrx, Loops& loops, const rpc::PassbandFrame& frame,
             double source)
    {
        const auto placed = bench.receiver(vrx);
        if (!placed) {
            return;
        }
        const Edges from = asked_edges(placed->receiver->params, placed->receiver->placement);
        const ui::AutoFilterDriver::Result fit =
            loops.filter.take(frame, source, tuned(*placed->receiver), seconds());
        if (!fit.apply) {
            return;
        }
        const Edges to{fit.apply->low_hz, fit.apply->high_hz};
        const auto changed = bench.change(vrx, [&](rpc::VrxParams& p) {
            p.passband_low = to.low;
            p.passband_high = to.high;
            p.bandwidth = 0;
        });
        if (changed) {
            bench.say(auto_filter_event(vrx, fit.apply->outcome, from, to));
        }
    }

    TuningOptions options_;
    // The receivers with either on, by the client's number.
    std::map<std::uint32_t, Loops> held_;
};

[[nodiscard]] std::string edges_json(const Edges& edges)
{
    return JsonObject().add_i64("lowHz", edges.low).add_i64("highHz", edges.high).str();
}

}  // namespace

std::span<const Operation> tuning_operations() { return kOperations; }

std::unique_ptr<Part> make_tuning(TuningOptions options)
{
    return std::make_unique<Tuning>(std::move(options));
}

std::string aft_event(std::uint32_t vrx, ui::AftState state, std::optional<double> error_hz)
{
    JsonObject o;
    o.add_u64("vrx", vrx).add_string("state", state_name(state));
    if (error_hz) {
        o.add_i64("errorHz", std::llround(*error_hz));
    } else {
        o.add_null("errorHz");
    }
    return event("aft", o);
}

std::string auto_filter_event(std::uint32_t vrx, ui::AutoFilterOutcome state, const Edges& from,
                              const Edges& to)
{
    return event("autoFilter", JsonObject()
                                   .add_u64("vrx", vrx)
                                   .add_string("state", state_name(state))
                                   .add_raw("from", edges_json(from))
                                   .add_raw("to", edges_json(to)));
}

}  // namespace revenant::gateway
