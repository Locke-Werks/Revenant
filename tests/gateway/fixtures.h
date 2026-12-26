// The published protocol examples in tests/gateway/fixtures, as code.
//
// The files are written from here and compared byte for byte against here, so
// what another client tests against is what this gateway does. To change one:
// change the code, raise kFixtureRevision, and run
//
//   test_gateway_core "[.write-fixtures]"
//
// Everything in them is invented: keys, codes, addresses and names.

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "tools/gateway/crypto.h"

namespace revenant::gateway::fixtures {

inline constexpr int kFixtureRevision = 14;

// A key made from written text, the same every time.
[[nodiscard]] SigningKey written_key(std::string_view text);
[[nodiscard]] Bytes written_bytes(std::string_view text, std::size_t count);

// A gateway in some state, one message, and what comes back.
struct OpeningCase {
    std::string name;
    std::string code_state;       // showing, spent, cancelled, tooOld, none
    bool paired = false;          // whether the client's key is in the list
    Bytes nonce;                  // of the gateway's hello
    std::string message;          // what the client sends
    bool opens = false;
    std::string error;            // the code of the refusal, empty when it opens or
                                  // when the gateway closes without a word
};
struct OpeningSetup {
    Digest fingerprint{};
    Bytes code;
    Bytes client_key;             // public
    std::string device;           // stands for the id the gateway gave the client
};
[[nodiscard]] OpeningSetup opening_setup();
[[nodiscard]] std::vector<OpeningCase> opening_cases();

struct CommandCase {
    std::string name;
    std::string message;
    std::string result;  // of the reply, empty when there is none
    std::string error;   // the code, empty for a valid command
};
[[nodiscard]] std::vector<CommandCase> command_cases();

struct EventCase {
    std::string name;
    std::string json;
};
[[nodiscard]] std::vector<EventCase> event_cases();

// Every file, by its path under tests/gateway/fixtures.
[[nodiscard]] std::map<std::string, std::string> all_files();

}  // namespace revenant::gateway::fixtures
