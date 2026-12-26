// The published examples of the parts' commands and events. Each part's own are
// in tests/gateway/<part>/cases.cpp, and fixtures.cpp puts them in the files.

#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "tools/gateway/arguments.h"
#include "tools/gateway/events.h"

namespace revenant::gateway::fixtures {

// 2026-01-01 12:00:00 UTC, when every example takes place.
inline constexpr std::int64_t kNoonNs = 1'767'268'800'000'000'000;

struct Cases {
    struct Command {
        std::string name;
        std::string op;
        std::string args;
        std::string result;
        std::string error;
    };
    struct Event {
        std::string name;
        std::string json;
    };
    std::vector<Command> commands;
    std::vector<Event> events;

    // `result` is JSON made by the code that makes it in the gateway.
    void valid(std::string_view op, std::string_view args, std::string result = "{}");
    void invalid(std::string name, std::string_view op, std::string_view args,
                 std::string_view error = code::kBadArgs);
    void event(std::string name, std::string json);
};

// A broadcast receiver, vrx 3 at 99.5 MHz, and the radio it is on.
[[nodiscard]] Receiver example_receiver();
[[nodiscard]] SourceState example_source();

// Each valid one passes the table, each other gets its error, and every
// operation in the table has an example.
void check_cases(const Cases& cases, std::span<const Operation> operations);

void add_controls(Cases& cases);
void add_tuning(Cases& cases);
void add_speech(Cases& cases);
void add_decoders(Cases& cases);
void add_rds(Cases& cases);
void add_images(Cases& cases);
void add_bursts(Cases& cases);
void add_voice(Cases& cases);
void add_library(Cases& cases);
void add_replay(Cases& cases);
void add_memories(Cases& cases);
void add_plugins(Cases& cases);

}  // namespace revenant::gateway::fixtures
