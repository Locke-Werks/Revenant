// What a client is told of speech to text, from plain values to JSON, and when
// on the wall clock a transcript was spoken.

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "core/rpc/types.h"
#include "tools/gateway/wire.h"

namespace revenant::gateway {

// `fault` is the gateway's own, a call the engine refused or a stream it ended.
// Without one, what the engine says of its recogniser is told instead.
[[nodiscard]] JsonObject transcription_fields(const rpc::TranscriptionStatus& status,
                                              const std::string& fault);
[[nodiscard]] std::string transcription_status_event(const rpc::TranscriptionStatus& status,
                                                     const std::string& fault);

struct SpokenAt {
    std::int64_t start_ns = 0;
    std::int64_t end_ns = 0;
};

// Where the source was at now_ns.
struct SourceNow {
    std::uint64_t index = 0;
    std::uint32_t rate_hz = 0;
};
// From the source's sample indices, or when those say nothing (the source is not
// known, or is another one since) from how long the recogniser took.
[[nodiscard]] SpokenAt spoken_at(const rpc::Transcript& transcript, std::int64_t now_ns,
                                 const std::optional<SourceNow>& source);
// On a replay, whose indices count from its own beginning: it is at replay_ns
// now and goes `speed` times as fast as the clock.
[[nodiscard]] SpokenAt spoken_in_replay(const rpc::Transcript& transcript, std::int64_t replay_ns,
                                        double speed);

// The system a P25 transcript was heard on, named as the call list names it, or
// empty.
[[nodiscard]] std::string system_of(const rpc::Transcript& transcript);
[[nodiscard]] std::optional<std::uint32_t> talkgroup_of(const rpc::Transcript& transcript);

// vrx 0 is a receiver nobody knows any more, and is left out.
[[nodiscard]] std::string transcript_event(std::uint32_t vrx, const rpc::Transcript& transcript,
                                           const SpokenAt& at,
                                           const std::optional<std::string>& alias);

}  // namespace revenant::gateway
