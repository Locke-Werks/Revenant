#include "tests/gateway/support/cases.h"
#include "tools/gateway/parts/replay/part.h"

namespace revenant::gateway::fixtures {

void add_replay(Cases& cases)
{
    rpc::TimeShiftExtent held;
    held.available = true;
    held.oldest_ns = kNoonNs - 120'000'000'000;
    held.newest_ns = kNoonNs;
    held.sample_rate = 2'400'000;
    held.center = 100'000'000;
    held.capacity_seconds = 120.0;
    held.capacity_bytes = 576'000'000;

    rpc::TimeShiftExtent replay = held;
    replay.replaying = true;
    replay.replay_ns = kNoonNs - 45'000'000'000;
    replay.replay_speed = 2.0;

    // The buffer was made anew and is empty.
    rpc::TimeShiftExtent empty;
    empty.capacity_seconds = 300.0;
    empty.capacity_bytes = 1'440'000'000;
    empty.limits = {.seconds = 300.0, .budget_bytes = 4'294'967'296};

    cases.valid("setTimeShift", R"({"seconds":300,"budgetBytes":"4294967296"})",
                time_shift_json(empty));
    cases.valid("startReplay", R"({"atNs":"1767268755000000000","speed":2})",
                time_shift_json(replay));
    cases.valid("stopReplay", "{}", time_shift_json(held));

    cases.invalid("setTimeShift past ten minutes", "setTimeShift", R"({"seconds":601})");
    cases.invalid("setTimeShift with bytes as a number", "setTimeShift",
                  R"({"budgetBytes":4294967296})");
    cases.invalid("setTimeShift past 16 GiB", "setTimeShift",
                  R"({"budgetBytes":"17179869185"})");
    cases.invalid("startReplay without a time", "startReplay", R"({"speed":2})");
    cases.invalid("startReplay with the time as a number", "startReplay",
                  R"({"atNs":1767268755000000000})");
    cases.invalid("startReplay too fast", "startReplay",
                  R"({"atNs":"1767268755000000000","speed":17})");

    cases.event("timeShift live", time_shift_event(held));
    cases.event("timeShift during a replay", time_shift_event(replay));
    cases.event("timeShift with nothing held", time_shift_event(empty));
}

}  // namespace revenant::gateway::fixtures
