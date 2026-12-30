#include "tools/gateway/engine_words.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <mutex>
#include <utility>
#include <vector>

#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

// In a pattern `*` is any short text. In a sentence $1 to $4 are those texts in
// order, and ^1 to ^4 the same in capitals, for a mode.
struct Known {
    std::string_view pattern;
    std::string_view sentence;
};

// The first that fits is taken, so the narrower one comes first.
constexpr auto kKnown = std::to_array<Known>({
    // The noise tools of a receiver.
    {"the noise blanker is not offered on *:",
     "The noise blanker cannot be used in ^1: there is no sound for it to work on."},
    {"a noise blanker threshold of * dB is outside [*, *]",
     "The noise blanker's threshold has to be between $2 and $3 dB."},
    {" notches asked for where at most * run", "At most $1 notches can be used at once."},
    {"the manual notch is not offered on *:",
     "A notch cannot be used in ^1: the pitch of a sound does not follow from its place in the "
     "passband there."},
    {"the automatic notch on cw needs a pitch above zero",
     "The automatic notch needs a CW pitch above zero, or it would remove the signal itself."},
    {"the automatic notch is not offered on *:",
     "The automatic notch cannot be used in ^1: tones have no fixed pitch there."},
    {"notch* depth of * dB is outside [*, *]",
     "The depth of a notch has to be between $3 and $4 dB."},
    {"notch* width of * Hz is outside [*, *]",
     "The width of a notch has to be between $3 and $4 Hz."},
    {" at * Hz from the carrier lands on no audio frequency in *:",
     "A notch cannot be set at $1 Hz from the carrier: nothing there can be heard in ^2."},
    {"noise reduction is not offered on *,",
     "Noise reduction cannot be used in ^1: there is no sound for it to work on."},
    {"a noise reduction strength of * is outside [*, *]",
     "The strength of the noise reduction has to be between $2 and $3."},
    {"the noise profile is not offered on *,",
     "The noise profile cannot be used in ^1: there is no sound for it to work on."},
    {"a noise profile strength of * dB is outside [*, *]",
     "The strength of the noise profile has to be between $2 and $3 dB."},

    // A receiver's place.
    {"Hz is outside the source's baseband span",
     "That frequency is outside the band the radio is receiving."},
    {"place: a * receiver needs * Hz of passband",
     "A receiver in ^1 needs $2 Hz, which is more than one can have at the radio's present "
     "sample rate."},
    {"a wideband tap's offset of", "That frequency is outside the band the radio is receiving."},
    {"no receiver * is registered", "That receiver is gone."},
    {"was on a time-shift replay that has ended", "The replay has ended."},
    {"asked for a time-shift receiver with no replay", "There is no replay to listen to."},
    {"the time-shift buffer holds nothing", "Nothing has been kept to replay yet."},

    // The radio.
    {"before a source is open", "No radio is open."},
    {"needs an open source", "No radio is open."},
    {"past the * ppb either way that a crystal error can be",
     "That correction is too large: no radio's clock is that far off."},
    {"runs on its own device's clock, so there is no pace",
     "A live radio cannot be played slower or faster."},
    {"length is not known, so there is no end to loop from",
     "This cannot be repeated: where it ends is not known."},
    {"the file source cannot tune",
     "A recording cannot be tuned: it holds only the band it was made at."},
    {"a capture cannot tune", "A recording cannot be tuned: it holds only the band it was made at."},
    {"the synthetic source cannot tune", "This test signal cannot be tuned."},
    {"cannot tune * Hz. It reaches", "The radio cannot tune to that frequency."},
    {"Hz this source tunes over", "The radio cannot tune to that frequency."},
    {"Hz is below DC", "The radio cannot tune to that frequency."},
    {"past the unsigned 32-bit hertz count", "The radio cannot tune to that frequency."},
    {"the file source has no gain stage",
     "A recording has no gain to set: it was set when the recording was made."},
    {"a capture has no gain stage",
     "A recording has no gain to set: it was set when the recording was made."},
    {"has no gain stage", "This radio has no such gain."},
    {"has no automatic gain on stage", "The radio cannot set this gain by itself."},
    {"no RTL-SDR is attached", "The radio is not connected to the computer."},
    {"there is no RTL-SDR at index", "The radio is not connected to the computer."},
    {"no attached RTL-SDR carries the serial", "The radio is not connected to the computer."},
    {"no HackRF is attached", "The radio is not connected to the computer."},
    {"no attached HackRF has serial", "The radio is not connected to the computer."},
    {"could not open the RTL-SDR",
     "The radio could not be opened. Another program may be using it."},
    {"is held by another process", "Another program is using the radio."},
    {"another process holds", "Another program is using the radio."},
    {"S/s is not a rate an RTL-SDR can take", "The radio cannot run at that sample rate."},
    {"is outside the HackRF's * to * S/s", "The radio cannot run at that sample rate."},
    {"the HackRF takes * to * S/s", "The radio cannot run at that sample rate."},

    // What was recorded.
    {"this engine keeps no rolling capture", "The engine is not keeping a capture."},
    {"The ring may have removed it", "That part of the capture is no longer kept."},
    {"holds no closed segments", "Nothing has been captured yet."},
    {"has nothing at or after from=", "Nothing was captured at that time."},
    {"has nothing between from= and to=", "Nothing was captured at that time."},
    {"has no samples between from= and to=", "Nothing was captured at that time."},
    {"which is empty or backwards", "The end of that time is not after its beginning."},
    {"for reading", "The recording could not be read."},

    // Decoders.
    {"there is no decoder called \"*\"", "The engine has no decoder called $1."},
    {"this engine has no decoder named '*'", "The engine has no decoder called $1."},
    {"the * decoder reads a receiver, not",
     "The $1 decoder works on a receiver, not on the whole band."},
    {"the * decoder reads the source's own stream",
     "The $1 decoder works on the whole band, not on a receiver."},
    {"the * decoder reads ", "The $1 decoder cannot read a receiver in this mode."},
    {"the * decoder needs at least * S/s and the open source",
     "The $1 decoder needs a sample rate of at least $2 S/s from the radio."},
    {"the * decoder on receiver * stopped:", "The $1 decoder stopped because of a fault."},
    {"RDS is decoded from an FM composite", "RDS is read from wfm receivers only."},
    {"a composite from a receiver needs", "The receiver is too narrow for RDS."},
    {"S/s of audio and the composite reaches", "The receiver is too narrow for RDS."},
    {"so the data band is outside the filter", "The receiver is too narrow for RDS."},

    // Sound and speech.
    {"because this engine has no * voice codec",
     "There is no sound: the engine has no voice codec for $1."},
    {"so there is no audio on it to subscribe to", "A receiver in this mode has no sound."},
    {"so there is nothing on it to listen to", "A receiver in this mode has no sound."},
    {"P25 voice stream stopped", "The voice decoder stopped because of a fault."},
    {"started without speech to text", "This engine does not transcribe."},
    {"the disk holding * is full", "The disk is full."},

    // Trunk following, and why a receiver went.
    {"is not a p25p1 receiver", "Following needs a receiver in p25p1 on the control channel."},
    {"the control channel is outside the span",
     "The control channel is outside the band the radio is receiving."},
    {"the control channel's receiver was retuned",
     "The receiver on the control channel was tuned to another frequency."},
    {"the control channel's receiver was removed",
     "The receiver on the control channel is gone."},
    {"the control channel's decoder ended", "The decoder on the control channel stopped."},
    {"following was switched off", "Following was switched off."},
    {"following moved to another control channel", "Following moved to another control channel."},
    {"the source closed", "The radio was closed."},
    {"the engine's source was closed", "The radio was closed."},
    {"the lease holder's last session ended", "The program that opened it left the engine."},
    {"the receiver was removed", "The receiver was removed."},
    {"switched off for the client's auto DV",
     "Automatic digital voice took the place of the plugin's receiver."},
    {"the plugin that opened this receiver removed it", "The plugin that opened it removed it."},
    {"P25 trunk follower took over", "The engine's trunk following took its place."},
    {"trunk following stopped", "Trunk following stopped."},
    {"the trunk follower could not retune it", "It could not be moved to the next call."},
    {"the trunk call it followed ended", "The call it followed ended."},
    {"the front end was retuned to", "The radio was tuned to another frequency."},

    // Finding signals.
    {"the wideband detector is not running", "The engine is not looking for signals now."},
    {"the detection threshold was * and it has to be between * and * dB",
     "The detection threshold has to be between $2 and $3 dB."},
    {"minConfidence was", "The lowest confidence has to be at least 0 and below 1."},
    {"minMargin was", "The lowest margin has to be at least 0 and below 1."},

    // The engine itself.
    {"login was refused", "The engine did not accept this gateway."},
    {"the engine was taken over by *, and", "The engine was taken over by $1."},
    {"in use: * since", "The engine is in use by $1."},
    {"the engine does not implement this call", "This engine is too old for that."},
    {"the connection to the engine is gone", "The connection to the engine was lost."},
    {"this client is not connected", "The engine is not running."},
    {"the engine did not answer", "The engine did not answer in time."},
    {"behind another call the engine has not answered", "The engine did not answer in time."},
    {"the engine was stopped", "The engine is stopping."},
    {"server is stopping", "The engine is stopping."},
    {"the RPC server stopped", "The engine is stopping."},
});

// Calls by the name core/rpc/client.cpp puts in front of its errors.
constexpr auto kCalls = std::to_array<std::pair<std::string_view, std::string_view>>({
    {"add_vrx", "The engine could not open the receiver."},
    {"calibration", "The engine could not read the radio's calibration."},
    {"captureCatalog", "The engine could not read the capture."},
    {"captureOccupancy", "The engine could not read the capture."},
    {"captureSearch", "The engine could not search the capture."},
    {"close_source", "The engine could not close the radio."},
    {"decoders", "The engine could not list its decoders."},
    {"detections", "The engine could not list the signals it found."},
    {"enginePlugins", "The engine could not list its plugins."},
    {"info", "The engine could not describe itself."},
    {"list_sources", "The engine could not list the radios."},
    {"open_source", "The engine could not open the radio."},
    {"rds_station", "The engine could not read RDS."},
    {"remove_vrx", "The engine could not close the receiver."},
    {"retune_source", "The engine could not tune the radio."},
    {"selectSignalProgram", "The engine could not change the program."},
    {"setSignalDecoder", "The engine could not switch the signal decoder of this receiver."},
    {"setTranscription", "The engine could not switch the transcription."},
    {"setVrxTranscribe", "The engine could not switch the transcription of this receiver."},
    {"set_calibration", "The engine could not set the radio's calibration."},
    {"set_comb_cancel", "The engine could not switch this noise tool."},
    {"set_detection_threshold", "The engine could not set the detection threshold."},
    {"set_impulse_excision", "The engine could not switch this noise tool."},
    {"set_plugin_receivers", "The engine could not switch the plugins' receivers."},
    {"set_rds_region", "The engine could not set the RDS region."},
    {"set_source_center", "The engine could not tune the radio."},
    {"set_source_gain", "The engine could not set the gain."},
    {"set_source_gain_auto", "The engine could not switch the automatic gain."},
    {"set_source_loop", "The engine could not switch the repeating."},
    {"set_source_pace", "The engine could not set the speed."},
    {"set_spur_cancel", "The engine could not switch this noise tool."},
    {"set_trunk_follow", "The engine could not follow the calls."},
    {"set_trunk_rules", "The engine could not set the rules for calls."},
    {"set_vrx_params", "The engine could not change the receiver."},
    {"signalDecoderStatus", "The engine could not say how the signal decoder is doing."},
    {"signalDecoders", "The engine could not list its signal decoders."},
    {"start_timeshift_replay", "The engine could not start the replay."},
    {"stop_timeshift_replay", "The engine could not stop the replay."},
    {"subscribeTranscripts", "The engine could not send the transcripts."},
    {"subscribe_audio", "The engine could not send the receiver's sound."},
    {"subscribe_decoded", "The engine could not start the decoder."},
    {"subscribe_passband", "The engine could not send the receiver's passband."},
    {"subscribe_wideband_decoded", "The engine could not start the decoder."},
    {"timeshift", "The engine could not set what it keeps to replay."},
    {"transcriptionStatus", "The engine could not say how the transcription is doing."},
    {"trunkStatus", "The engine could not say which calls it follows."},
    {"vocoderPlugins", "The engine could not list its voice codecs."},
    {"vrx_status", "The engine could not describe the receiver."},
});

constexpr std::size_t kLongestCapture = 40;
constexpr std::string_view kSeeLog = " The gateway's log says why.";

// The texts the stars stood for, or nothing.
[[nodiscard]] bool fits(std::string_view text, std::string_view pattern,
                        std::vector<std::string_view>& stars)
{
    std::vector<std::string_view> parts;
    for (std::size_t from = 0;;) {
        const std::size_t star = pattern.find('*', from);
        parts.push_back(pattern.substr(from, star - from));
        if (star == std::string_view::npos) {
            break;
        }
        from = star + 1;
    }
    for (std::size_t start = text.find(parts.front()); start != std::string_view::npos;
         start = text.find(parts.front(), start + 1)) {
        stars.clear();
        std::size_t at = start + parts.front().size();
        bool all = true;
        for (std::size_t i = 1; i < parts.size() && all; ++i) {
            const std::size_t next = text.find(parts[i], at);
            all = next != std::string_view::npos && next - at <= kLongestCapture;
            if (all) {
                stars.push_back(text.substr(at, next - at));
                at = next + parts[i].size();
            }
        }
        if (all) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string filled(std::string_view sentence,
                                 const std::vector<std::string_view>& stars)
{
    std::string out;
    for (std::size_t i = 0; i < sentence.size(); ++i) {
        const char c = sentence[i];
        const std::size_t n = (c == '$' || c == '^') && i + 1 < sentence.size()
                                  ? static_cast<std::size_t>(sentence[i + 1] - '1')
                                  : stars.size();
        if (n >= stars.size()) {
            out += c;
            continue;
        }
        ++i;
        const std::string_view star = stars[n] == "+0" ? std::string_view("0") : stars[n];
        for (const char s : star) {
            out += c == '^' && s >= 'a' && s <= 'z' ? static_cast<char>(s - 'a' + 'A') : s;
        }
    }
    return out;
}

// No text of the engine's looks like this: they begin with the call's name.
[[nodiscard]] bool own_sentence(std::string_view text)
{
    const std::string_view word = text.substr(0, text.find(' '));
    return text.front() >= 'A' && text.front() <= 'Z' && text.back() == '.' &&
           word.find(':') == std::string_view::npos;
}

// Some of these come again with every poll, so one that was written lately is
// not written again.
void log(std::string_view raw)
{
    using Clock = std::chrono::steady_clock;
    constexpr std::size_t kRemembered = 32;
    constexpr auto kAgain = std::chrono::minutes(10);
    static std::mutex mutex;
    static std::deque<std::pair<std::string, Clock::time_point>> written;

    std::string line = plain_text(raw, 4096);
    const auto now = Clock::now();
    const std::lock_guard lock(mutex);
    std::erase_if(written, [&](const auto& w) { return now - w.second > kAgain; });
    if (std::ranges::any_of(written, [&](const auto& w) { return w.first == line; })) {
        return;
    }
    std::fprintf(stderr, "revenant-gateway: %s\n", line.c_str());
    if (written.size() == kRemembered) {
        written.pop_front();
    }
    written.emplace_back(std::move(line), now);
}

[[nodiscard]] std::string worded(std::string_view raw, std::string_view otherwise,
                                 ErrorCategory category)
{
    if (raw.empty() || own_sentence(raw)) {
        return std::string(raw);
    }
    log(raw);
    std::vector<std::string_view> stars;
    for (const Known& known : kKnown) {
        if (fits(raw, known.pattern, stars)) {
            return plain_text(filled(known.sentence, stars), kMostPlainSentence);
        }
    }
    switch (category) {
    case ErrorCategory::TimedOut:
        return "The engine did not answer in time.";
    case ErrorCategory::Unreachable:
        return "The engine is not running.";
    case ErrorCategory::Disconnected:
        return "The connection to the engine was lost.";
    default:
        break;
    }
    if (otherwise.empty()) {
        const std::string_view call = raw.substr(0, raw.find(": "));
        const auto it = std::ranges::find(kCalls, call, [](const auto& c) { return c.first; });
        otherwise = it == kCalls.end() ? std::string_view("The engine refused that.") : it->second;
    }
    return std::string(otherwise) + std::string(kSeeLog);
}

}  // namespace

std::string engine_sentence(std::string_view raw, std::string_view otherwise)
{
    return worded(raw, otherwise, ErrorCategory::Unclassified);
}

std::string engine_sentence(const Error& error, std::string_view otherwise)
{
    return worded(error.message, otherwise, error.category);
}

std::string unsaved_sentence(const Error& error)
{
    if (!error.message.empty() && own_sentence(error.message)) {
        return error.message;
    }
    log(error.message);
    return "This computer could not save the change." + std::string(kSeeLog);
}

}  // namespace revenant::gateway
