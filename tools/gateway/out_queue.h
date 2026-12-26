// What waits to be sent to one client, in three queues, and which goes next.
//
// One connection carries everything, so what waits here decides what is late.
// The next frame always comes from the first queue that has one:
//
//   1. Sound, kMaxSoundQueued packets. Past that the oldest is dropped.
//   2. JSON. kMaxJsonQueued messages or kMaxJsonBytes waiting is a client that
//      stopped reading: overflowed() turns true and the connection closes with
//      "flood".
//   3. Pictures. One row waiting for each view and each passband, a newer one
//      taking its place; then image rows and history. Neither is replaced, and
//      past kMaxImageBytes waiting new image rows are dropped; the picture's
//      next frame says so, and the frame that ends it is never dropped.
//
// A row that took another's place is flagged as following a gap, so the
// client's picture shows the hole instead of closing it up.
//
// Holds whole frames, header included. Not thread safe; it lives on the
// gateway's loop.

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string_view>

#include "tools/gateway/frames.h"

namespace revenant::gateway {

inline constexpr std::size_t kMaxSoundQueued = 25;
inline constexpr std::size_t kMaxJsonQueued = 2000;
inline constexpr std::size_t kMaxJsonBytes = 4 * 1024 * 1024;
// Room for the largest picture the gateway keeps, and what comes in beside it.
inline constexpr std::size_t kMaxImageBytes = 48 * 1024 * 1024;

class OutQueue {
public:
    void json(std::string_view text);
    void sound(const SoundPacket& packet);
    void row(SpectrumRow row);
    void passband(const PassbandRow& row);
    void history(SpectrumRow row);
    void image(ImageRows rows);
    [[nodiscard]] std::size_t image_bytes() const { return image_bytes_; }
    // Rows from history() that have not gone yet. They are never dropped and
    // there can be megabytes, so nobody asks for more until this is false.
    [[nodiscard]] bool sending_history() const { return history_waiting_ != 0; }

    // Rows waiting for a view or a passband that was turned off.
    void forget_view(std::uint8_t view);
    void forget_passband(std::uint32_t vrx);
    void forget_sound() { sound_.clear(); }
    // Everything but JSON, for `foreground` off.
    void forget_pictures();

    [[nodiscard]] std::optional<Bytes> next();
    [[nodiscard]] bool empty() const;
    [[nodiscard]] bool overflowed() const { return overflowed_; }
    // Frames next() has given so far.
    [[nodiscard]] std::uint64_t taken() const { return taken_; }

    struct Counters {
        std::uint64_t rows_sent = 0;
        std::uint64_t rows_replaced = 0;
        std::uint64_t sound_sent = 0;
        std::uint64_t sound_dropped = 0;
    };
    [[nodiscard]] const Counters& counters() const { return counters_; }

private:
    std::deque<Bytes> sound_;
    std::deque<Bytes> json_;
    std::size_t json_bytes_ = 0;
    bool overflowed_ = false;
    std::uint64_t taken_ = 0;
    std::map<std::uint8_t, SpectrumRow> rows_;
    std::map<std::uint32_t, Bytes> passbands_;
    struct Picture {
        Bytes frame;
        bool history = false;
    };
    std::deque<Picture> pictures_;
    std::size_t history_waiting_ = 0;
    std::size_t image_bytes_ = 0;
    std::set<std::uint32_t> lossy_;  // pictures whose loss has not been told
    // The view served last, so two views share the line turn by turn.
    std::uint8_t last_view_ = 1;
    bool passband_turn_ = false;
    std::uint32_t last_passband_ = 0;
    Counters counters_;
};

// How many rows a second a client is sent: 60, halved to 30 and to 15 when rows
// have been replaced throughout a second, and a step back up after 5 s without
// a loss.
class RowRate {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr double kFull = 60.0;
    static constexpr double kLeast = 15.0;

    // The queue's count of replaced rows so far. Call a few times a second.
    void observe(std::uint64_t replaced, Clock::time_point now);

    [[nodiscard]] double rate() const { return rate_; }

private:
    double rate_ = kFull;
    std::uint64_t replaced_ = 0;
    std::optional<Clock::time_point> losing_since_;
    std::optional<Clock::time_point> clean_since_;
};

}  // namespace revenant::gateway
