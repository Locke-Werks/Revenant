// Signal decoder plugins on a receiver: which receivers one can serve, when it
// has to be started again, and what the lines beside its switch say. Qt-free,
// so ui/tests holds the rules; ui/models/signal_decoder_link.cpp applies them.
//
// RECONCILED, NOT COMMANDED, the way the audio and speech to text are. The
// engine ends a decoder with its receiver, and this client replaces a receiver
// by removing and adding it: a mode change, a filter width the engine cannot
// change in place, RDS raising the rate, a reconnection. So the switch is kept
// against the rack entry, which survives all of those, the supervisor is
// handed the list of what is wanted, and it starts a decoder whenever the
// entry's receiver has an id it has not started one on.
//
// SERIALS TELL A PRESS FROM AN ECHO. Each press of the switch and each choice
// of a program takes a new number, and a report carries the number it answers.
// A decoder that ended by itself switches off only the press that started it,
// never a later one.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/rpc/types.h"
#include "models/mode_choice.h"

namespace revenant::ui {

// ---------------------------------------------------------------------------
// Which receivers can be served
// ---------------------------------------------------------------------------

// The name of the first loaded plugin that reads this mode, or empty. The
// first, because that is the engine's own rule for a request naming none.
[[nodiscard]] inline std::string signal_decoder_for(const rpc::SignalDecoderPlugins& plugins,
                                                    rpc::Demod demod)
{
    const auto index = static_cast<std::size_t>(demod);
    if (index >= kDemodNames.size()) {
        return {};
    }
    const std::string_view mode = kDemodNames[index];
    for (const rpc::SignalDecoderFile& file : plugins.files) {
        if (file.loaded && !file.name.empty() &&
            std::find(file.modes.begin(), file.modes.end(), mode) != file.modes.end()) {
            return file.name;
        }
    }
    return {};
}

// A receiver in the rack, as far as this question goes.
struct SignalDecoderReceiver {
    std::uint64_t key = 0;
    rpc::Demod demod = rpc::Demod::Nfm;

    // On the time-shift replay, where the engine refuses a decoder.
    bool timeshift = false;
};

[[nodiscard]] inline std::string signal_decoder_offered(const rpc::SignalDecoderPlugins& plugins,
                                                        const SignalDecoderReceiver& receiver)
{
    return receiver.timeshift ? std::string{} : signal_decoder_for(plugins, receiver.demod);
}

[[nodiscard]] inline int signal_decoder_count(const rpc::SignalDecoderPlugins& plugins)
{
    return static_cast<int>(
        std::count_if(plugins.files.begin(), plugins.files.end(),
                      [](const rpc::SignalDecoderFile& file) { return file.loaded; }));
}

// ---------------------------------------------------------------------------
// What the operator chose, and what the supervisor is asked for
// ---------------------------------------------------------------------------

// One rack entry's switch. Stays on through a mode no plugin reads, so going
// back to one that is read brings the decoder back.
struct SignalDecoderChoice {
    std::uint64_t key = 0;
    bool on = false;
    std::uint64_t serial = 0;

    // A program picked and not yet seen in a status.
    std::optional<std::uint32_t> program;
    std::uint64_t program_serial = 0;

    // Why it went off by itself. Cleared by the next press.
    std::string fault;
};

struct SignalDecoderWant {
    std::uint64_t key = 0;

    // The mode this was worked out for. The supervisor may still hold the
    // receiver in its old mode, and waits until it does not.
    rpc::Demod demod = rpc::Demod::Nfm;
    std::string plugin;
    std::uint64_t serial = 0;
    std::optional<std::uint32_t> program;
    std::uint64_t program_serial = 0;

    friend bool operator==(const SignalDecoderWant&, const SignalDecoderWant&) = default;
};

[[nodiscard]] inline std::vector<SignalDecoderWant> signal_decoder_wants(
    const std::vector<SignalDecoderChoice>& choices,
    const std::vector<SignalDecoderReceiver>& receivers, const rpc::SignalDecoderPlugins& plugins)
{
    std::vector<SignalDecoderWant> out;
    for (const SignalDecoderChoice& choice : choices) {
        if (!choice.on) {
            continue;
        }
        for (const SignalDecoderReceiver& receiver : receivers) {
            if (receiver.key != choice.key) {
                continue;
            }
            std::string plugin = signal_decoder_offered(plugins, receiver);
            if (plugin.empty()) {
                continue;
            }
            SignalDecoderWant want;
            want.key = choice.key;
            want.demod = receiver.demod;
            want.plugin = std::move(plugin);
            want.serial = choice.serial;
            want.program = choice.program;
            want.program_serial = choice.program_serial;
            out.push_back(std::move(want));
        }
    }
    return out;
}

// ---------------------------------------------------------------------------
// What the supervisor has running
// ---------------------------------------------------------------------------

struct SignalDecoderRun {
    std::uint64_t key = 0;

    // The receiver id it was started on, zero for not yet.
    std::uint64_t vrx = 0;
    std::string plugin;
    std::uint64_t serial = 0;

    // The receiver's offset at the last answer, which says whether a rebuilt
    // receiver is still on the same signal.
    std::int64_t center = 0;

    // A program still to be asked for, once the list has it.
    std::optional<std::uint32_t> program;
    std::uint64_t program_serial = 0;
    std::uint64_t program_refused = 0;

    // Refused, or ended by itself: not started again until another press.
    bool ended = false;
    std::string fault;
    rpc::SignalDecoderStatus status;
};

// The receiver behind an entry as the supervisor holds it now.
struct SignalDecoderLive {
    std::uint64_t vrx = 0;
    rpc::Demod demod = rpc::Demod::Nfm;
    std::int64_t center = 0;
    bool timeshift = false;
};

// Whether the engine has to be asked to turn this one on.
[[nodiscard]] inline bool signal_decoder_starts(const SignalDecoderWant& want,
                                                const SignalDecoderRun& run,
                                                const SignalDecoderLive& live)
{
    if (live.vrx == 0 || live.timeshift || live.demod != want.demod) {
        return false;
    }
    if (run.ended) {
        return run.serial != want.serial;
    }
    return run.vrx != live.vrx || run.plugin != want.plugin;
}

// The engine refused it, or ended it. The sentence is the engine's.
inline void signal_decoder_ended(SignalDecoderRun& run, std::string why)
{
    run.ended = true;
    run.fault = why.empty() ? std::string("the decoder stopped and gave no reason")
                            : std::move(why);
    run.program.reset();
    run.status = {};
}

// Before a start: the run now stands for this want on this receiver. The
// program that was playing is asked for again on a receiver rebuilt in place,
// and not on one that has moved, where the same number is another station's.
inline void signal_decoder_begin(SignalDecoderRun& run, const SignalDecoderWant& want,
                                 const SignalDecoderLive& live)
{
    const bool rebuilt = run.vrx != 0 && !run.ended && run.plugin == want.plugin &&
                         run.center == live.center;
    if (!rebuilt) {
        run.program.reset();
    } else if (!run.program) {
        run.program = run.status.program;
    }
    run.key = want.key;
    run.vrx = live.vrx;
    run.plugin = want.plugin;
    run.serial = want.serial;
    run.center = live.center;
    run.ended = false;
    run.fault.clear();
    run.status = {};
}

// An answer about a run, from the start or from a poll.
inline void signal_decoder_answered(SignalDecoderRun& run, rpc::SignalDecoderStatus status,
                                    std::int64_t center)
{
    if (!status.on) {
        signal_decoder_ended(run, std::move(status.fault));
        return;
    }
    if (center != run.center) {
        run.program.reset();
        run.center = center;
    }
    run.status = std::move(status);
}

// Takes a program picked since the last pass into the run.
inline void signal_program_taken(SignalDecoderRun& run, const SignalDecoderWant& want)
{
    if (want.program_serial == run.program_serial) {
        return;
    }
    run.program_serial = want.program_serial;
    if (want.program) {
        run.program = want.program;
    }
}

// The program to ask the engine for now, taken out of the run. Held until the
// list has it, since the engine refuses an id that is not there.
[[nodiscard]] inline std::optional<std::uint32_t> signal_program_due(SignalDecoderRun& run)
{
    if (!run.program || run.ended) {
        return std::nullopt;
    }
    if (run.status.program == run.program) {
        run.program.reset();
        return std::nullopt;
    }
    const std::uint32_t id = *run.program;
    const auto& listed = run.status.programs;
    if (std::none_of(listed.begin(), listed.end(),
                     [id](const rpc::SignalDecoderProgram& one) { return one.id == id; })) {
        return std::nullopt;
    }
    run.program.reset();
    return id;
}

// ---------------------------------------------------------------------------
// The way back
// ---------------------------------------------------------------------------

struct SignalDecoderReport {
    std::uint64_t key = 0;
    std::uint64_t serial = 0;
    std::uint64_t program_refused = 0;
    bool ended = false;
    std::string fault;
    rpc::SignalDecoderStatus status;

    friend bool operator==(const SignalDecoderReport&, const SignalDecoderReport&) = default;
};

// The status only while it is about the receiver the entry has now: one read
// from a receiver since replaced says nothing about the new one.
[[nodiscard]] inline SignalDecoderReport signal_decoder_report(const SignalDecoderRun& run,
                                                               std::uint64_t live_vrx)
{
    SignalDecoderReport out;
    out.key = run.key;
    out.serial = run.serial;
    out.program_refused = run.program_refused;
    out.ended = run.ended;
    out.fault = run.fault;
    if (live_vrx != 0 && live_vrx == run.vrx) {
        out.status = run.status;
    }
    return out;
}

// The report about this choice as it stands, or null: none yet, or one that
// answers an earlier press.
[[nodiscard]] inline const SignalDecoderReport* signal_decoder_report_for(
    const std::vector<SignalDecoderReport>& reports, const SignalDecoderChoice& choice)
{
    const auto it = std::find_if(reports.begin(), reports.end(),
                                 [&choice](const SignalDecoderReport& one) {
                                     return one.key == choice.key && one.serial == choice.serial;
                                 });
    return it == reports.end() ? nullptr : &*it;
}

// Brings a choice up to what the engine did with it: off when the decoder
// ended, and a picked program let go of once it plays, is refused, or is no
// longer listed.
inline void signal_decoder_settle(SignalDecoderChoice& choice, const SignalDecoderReport& report)
{
    if (!choice.on || report.key != choice.key || report.serial != choice.serial) {
        return;
    }
    if (report.ended) {
        choice.on = false;
        choice.program.reset();
        choice.fault = report.fault;
        return;
    }
    if (!choice.program) {
        return;
    }
    const auto& listed = report.status.programs;
    const std::uint32_t id = *choice.program;
    const bool dropped =
        !listed.empty() &&
        std::none_of(listed.begin(), listed.end(),
                     [id](const rpc::SignalDecoderProgram& one) { return one.id == id; });
    if (dropped || report.status.program == choice.program ||
        report.program_refused == choice.program_serial) {
        choice.program.reset();
    }
}

// ---------------------------------------------------------------------------
// What the lines say
// ---------------------------------------------------------------------------

// Text off the air on one line: control characters become spaces, and the ends
// are trimmed. A newline inside a label would make it taller.
[[nodiscard]] inline std::string signal_text_line(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        out.push_back(byte < 0x20U || byte == 0x7FU ? ' ' : c);
    }
    const std::size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    const std::size_t last = out.find_last_not_of(' ');
    return out.substr(first, last - first + 1);
}

[[nodiscard]] inline std::string signal_program_text(const rpc::SignalDecoderProgram& program)
{
    std::string name = signal_text_line(program.name);
    return name.empty() ? "Program " + std::to_string(program.id) : name;
}

// Title and artist, with the separator the RDS lines use, or whichever of the
// two there is.
[[nodiscard]] inline std::string signal_track_text(std::string_view title,
                                                   std::string_view artist)
{
    std::string out = signal_text_line(title);
    const std::string who = signal_text_line(artist);
    if (!out.empty() && !who.empty()) {
        out += "  \xC2\xB7  ";
    }
    return out + who;
}

[[nodiscard]] inline std::string signal_lock_text(const rpc::SignalDecoderStatus& status)
{
    if (!status.on) {
        return "starting";
    }
    return status.locked ? "locked" : "no lock";
}

[[nodiscard]] inline std::string signal_lock_detail(const rpc::SignalDecoderStatus& status)
{
    if (!status.on) {
        return "waiting for the decoder's first answer";
    }
    std::string out = status.locked ? "the decoder has the signal"
                                    : "the decoder has not found a signal here";
    if (status.quality >= 0.0F) {
        const float held = std::min(status.quality, 1.0F);
        out += ", quality " + std::to_string(std::lround(held * 100.0F)) + "%";
    }
    out += status.audible ? ". You are hearing the decoder."
                          : ". You are hearing the receiver.";
    return out;
}

// Everything the control draws for one receiver.
struct SignalDecoderView {
    bool available = false;
    std::string name;
    bool on = false;
    bool locked = false;
    bool audible = false;
    float quality = -1.0F;
    std::string lock_text;
    std::string lock_detail;
    std::vector<rpc::SignalDecoderProgram> programs;

    // Where the current program is in the list, or -1. The one picked, from
    // the moment it is picked, until the engine has answered.
    int program_index = -1;
    std::string station;
    std::string title;
    std::string artist;
    std::string track;
    std::string note;
    std::string fault;

    friend bool operator==(const SignalDecoderView&, const SignalDecoderView&) = default;
};

// name is signal_decoder_offered's answer; empty hides the whole control.
[[nodiscard]] inline SignalDecoderView signal_decoder_view(std::string name,
                                                           const SignalDecoderChoice* choice,
                                                           const SignalDecoderReport* report)
{
    SignalDecoderView out;
    if (name.empty()) {
        return out;
    }
    out.available = true;
    out.name = std::move(name);
    if (choice == nullptr) {
        return out;
    }
    out.fault = signal_text_line(choice->fault);
    if (!choice->on) {
        return out;
    }
    out.on = true;

    const rpc::SignalDecoderStatus status =
        report == nullptr ? rpc::SignalDecoderStatus{} : report->status;
    out.locked = status.locked;
    out.audible = status.audible;
    out.quality = status.quality;
    out.lock_text = signal_lock_text(status);
    out.lock_detail = signal_lock_detail(status);
    const std::optional<std::uint32_t> current =
        choice->program ? choice->program : status.program;
    for (const rpc::SignalDecoderProgram& program : status.programs) {
        if (current == program.id) {
            out.program_index = static_cast<int>(out.programs.size());
        }
        out.programs.push_back({program.id, signal_program_text(program)});
    }
    out.station = signal_text_line(status.station);
    out.title = signal_text_line(status.title);
    out.artist = signal_text_line(status.artist);
    out.track = signal_track_text(status.title, status.artist);
    out.note = signal_text_line(status.note);
    if (out.fault.empty()) {
        out.fault = report == nullptr ? std::string{} : signal_text_line(report->fault);
    }
    return out;
}

}  // namespace revenant::ui
