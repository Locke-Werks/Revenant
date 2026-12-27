// An engine for EngineLink to connect to, in the test's own process: one signal
// at a frequency the test chose, in frames laid out as the engine lays them out
// (core/engine/graph.cpp, spectrum_geometry_for), and one detection of it.
//
// Only what a connection needs is served. Every other call answers
// unimplemented, which EngineLink takes from an engine older than the call.

#pragma once

#include <cstdint>
#include <memory>

#include "core/rpc/token.h"

namespace revenant::ui::test {

inline constexpr std::int64_t kSourceRate = 2'400'000;
inline constexpr std::int64_t kSourceCentre = 100'000'000;

// Sixteen coarse channels at this rate are 150 kHz apart, so the half channel
// the engine puts below the band is 75 kHz wide.
inline constexpr std::uint32_t kChannels = 16;
inline constexpr std::uint32_t kTransform = 512;
inline constexpr std::uint32_t kBins = kChannels * kTransform / 2;
inline constexpr double kBinHz = static_cast<double>(kSourceRate) / kBins;

// How the engine lists a detection in the band's top half channel. The frame
// is the same from both.
enum class Lists {
    OneRateLow,  // up to v0.13.0, as its frame has it
    True,        // since
};

class StandInEngine {
public:
    // signal_hz is the absolute frequency the signal is received at, inside
    // the band the source samples.
    explicit StandInEngine(std::int64_t signal_hz, Lists lists = Lists::True);
    ~StandInEngine();

    StandInEngine(const StandInEngine&) = delete;
    StandInEngine& operator=(const StandInEngine&) = delete;

    [[nodiscard]] std::uint16_t port() const { return port_; }

    // What REVENANT_RPC_TOKEN has to hold. Any token is accepted.
    [[nodiscard]] static rpc::Token token();

private:
    // kj stays out of this header: it does not compile after Qt's.
    struct Loop;
    std::unique_ptr<Loop> loop_;
    std::uint16_t port_ = 0;
};

}  // namespace revenant::ui::test
