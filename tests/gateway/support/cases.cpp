#include "tests/gateway/support/cases.h"

#include <algorithm>
#include <format>
#include <set>
#include <utility>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/commands.h"

namespace revenant::gateway::fixtures {

void Cases::valid(std::string_view op, std::string_view args, std::string result)
{
    commands.push_back({std::string(op), std::string(op), std::string(args), std::move(result), {}});
}

void Cases::invalid(std::string name, std::string_view op, std::string_view args,
                    std::string_view error)
{
    commands.push_back(
        {std::move(name), std::string(op), std::string(args), {}, std::string(error)});
}

void Cases::event(std::string name, std::string json)
{
    events.push_back({std::move(name), std::move(json)});
}

Receiver example_receiver()
{
    Receiver r;
    r.vrx = 3;
    r.n = 1;
    r.hz = 99'500'000;
    r.params.demod = rpc::Demod::Wfm;
    r.params.bandwidth = 180'000;
    r.placement.channel_rate = 300'000;
    r.placement.residual = {12'500, 1};
    r.placement.granted_low = -90'000;
    r.placement.granted_high = 90'000;
    r.demod_rate = 300'000;
    r.audio_rate = 48'000;
    return r;
}

SourceState example_source()
{
    rpc::GainStage tuner;
    tuner.name = "tuner";
    tuner.max_db = 49.6;
    tuner.steps_db = {0.0, 0.9, 1.4, 20.7, 49.6};
    tuner.has_auto = true;
    tuner.in_force_db = 20.7;

    SourceState s;
    s.open = true;
    s.uri = "rtlsdr://00000001?freq=100000000&rate=2400000";
    s.name = "RTL-SDR Blog V4";
    s.backend = "rtlsdr";
    s.center_hz = 100'000'000;
    s.rate_hz = 2'400'000;
    s.can_retune = true;
    s.low_hz = 24'000'000;
    s.high_hz = 1'766'000'000;
    s.live = true;
    s.running = true;
    s.epoch = 1;
    s.realtime_factor = 1.0;
    s.gains = {tuner};
    s.native_format = "cu8";
    return s;
}

void check_cases(const Cases& cases, std::span<const Operation> operations)
{
    std::set<std::string> seen;
    for (const Cases::Command& c : cases.commands) {
        INFO(c.name << ": " << c.op << " " << c.args);
        const auto it = std::ranges::find(operations, std::string_view(c.op), &Operation::op);
        REQUIRE(it != operations.end());
        const auto parsed = parse_client_message(
            std::format(R"({{"id":1,"op":"{}","args":{}}})", c.op, c.args.empty() ? "{}" : c.args));
        REQUIRE(parsed.has_value());
        const auto refusal = parsed->refusal ? parsed->refusal : check_args(parsed->command, &*it);
        if (c.error.empty()) {
            INFO((refusal ? refusal->message : ""));
            CHECK_FALSE(refusal.has_value());
            CHECK(as_args(c.result).has_value());
            seen.insert(c.op);
        } else {
            REQUIRE(refusal.has_value());
            CHECK(refusal->code == c.error);
            CHECK_FALSE(refusal->message.empty());
        }
    }
    for (const Operation& operation : operations) {
        INFO(operation.op);
        CHECK(seen.contains(std::string(operation.op)));
    }
    for (const Cases::Event& e : cases.events) {
        INFO(e.name << ": " << e.json);
        const auto event = as_args(e.json);
        REQUIRE(event.has_value());
        CHECK(event->get_string("event").has_value());
    }
}

}  // namespace revenant::gateway::fixtures
