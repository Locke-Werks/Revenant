// Signal decoder plugins, the client's half, models/signal_decoder.h: which
// receivers a plugin can serve, when a decoder is started again, how a report
// finds the switch it answers, and what the lines say.
//
// EVERY CASE NAMES THE WRONG IMPLEMENTATION IT REJECTS, on the rule the rest
// of ui/tests follows.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/rpc/types.h"
#include "models/signal_decoder.h"

using revenant::rpc::Demod;
using revenant::rpc::SignalDecoderFile;
using revenant::rpc::SignalDecoderPlugins;
using revenant::rpc::SignalDecoderStatus;
using revenant::ui::signal_decoder_answered;
using revenant::ui::signal_decoder_begin;
using revenant::ui::signal_decoder_count;
using revenant::ui::signal_decoder_ended;
using revenant::ui::signal_decoder_for;
using revenant::ui::signal_decoder_offered;
using revenant::ui::signal_decoder_report;
using revenant::ui::signal_decoder_report_for;
using revenant::ui::signal_decoder_settle;
using revenant::ui::signal_decoder_starts;
using revenant::ui::signal_decoder_view;
using revenant::ui::signal_decoder_wants;
using revenant::ui::signal_lock_detail;
using revenant::ui::signal_lock_text;
using revenant::ui::signal_program_due;
using revenant::ui::signal_program_taken;
using revenant::ui::signal_program_text;
using revenant::ui::signal_text_line;
using revenant::ui::signal_track_text;
using revenant::ui::SignalDecoderChoice;
using revenant::ui::SignalDecoderLive;
using revenant::ui::SignalDecoderReport;
using revenant::ui::SignalDecoderRun;
using revenant::ui::SignalDecoderView;
using revenant::ui::SignalDecoderWant;

namespace {

[[nodiscard]] SignalDecoderFile plugin_file(const std::string& name,
                                            const std::vector<std::string>& modes, bool loaded)
{
    SignalDecoderFile out;
    out.file = name + ".dll";
    out.loaded = loaded;
    out.name = name;
    out.modes = modes;
    return out;
}

[[nodiscard]] SignalDecoderPlugins two_plugins()
{
    SignalDecoderPlugins out;
    out.scanned = true;
    out.files = {plugin_file("refused", {"wfm"}, false), plugin_file("alpha", {"wfm", "am"}, true),
                 plugin_file("beta", {"am", "usb"}, true)};
    return out;
}

[[nodiscard]] SignalDecoderChoice switched_on(std::uint64_t key, std::uint64_t serial)
{
    SignalDecoderChoice out;
    out.key = key;
    out.on = true;
    out.serial = serial;
    return out;
}

[[nodiscard]] SignalDecoderWant want_alpha()
{
    SignalDecoderWant out;
    out.key = 1;
    out.demod = Demod::Wfm;
    out.plugin = "alpha";
    out.serial = 5;
    return out;
}

[[nodiscard]] SignalDecoderLive live_on(std::uint64_t vrx, std::int64_t center)
{
    SignalDecoderLive out;
    out.vrx = vrx;
    out.demod = Demod::Wfm;
    out.center = center;
    return out;
}

[[nodiscard]] SignalDecoderStatus playing(std::uint32_t program)
{
    SignalDecoderStatus out;
    out.on = true;
    out.plugin = "alpha";
    out.locked = true;
    out.audible = true;
    out.programs = {{1, "One"}, {2, ""}};
    out.program = program;
    return out;
}

}  // namespace

// Rejects taking a file that did not load, which still carries its name, and
// taking the last match where the engine takes the first.
TEST_CASE("the first loaded plugin that reads the mode serves the receiver")
{
    const SignalDecoderPlugins plugins = two_plugins();
    CHECK(signal_decoder_for(plugins, Demod::Wfm) == "alpha");
    CHECK(signal_decoder_for(plugins, Demod::Am) == "alpha");
    CHECK(signal_decoder_for(plugins, Demod::Usb) == "beta");
    CHECK(signal_decoder_for(plugins, Demod::Nfm).empty());
    CHECK(signal_decoder_for(SignalDecoderPlugins{}, Demod::Wfm).empty());
    CHECK(signal_decoder_count(plugins) == 2);
}

// Rejects offering a control the engine would refuse on every press.
TEST_CASE("no plugin is offered on a time-shift receiver")
{
    const SignalDecoderPlugins plugins = two_plugins();
    CHECK(signal_decoder_offered(plugins, {1, Demod::Wfm, false}) == "alpha");
    CHECK(signal_decoder_offered(plugins, {1, Demod::Wfm, true}).empty());
}

// Rejects asking for a receiver whose switch is off, one whose mode nothing
// reads, and one that has left the rack.
TEST_CASE("a plugin is wanted only on a receiver that is on and served")
{
    const SignalDecoderPlugins plugins = two_plugins();
    std::vector<SignalDecoderChoice> choices = {switched_on(1, 5), switched_on(2, 6),
                                                switched_on(3, 7), switched_on(4, 8)};
    choices[2].on = false;
    const auto wants = signal_decoder_wants(
        choices, {{1, Demod::Wfm, false}, {2, Demod::Nfm, false}, {3, Demod::Wfm, false}},
        plugins);
    REQUIRE(wants.size() == 1);
    CHECK(wants[0] == want_alpha());

    // The switch outlives the unserved mode, so changing back is enough.
    const auto back = signal_decoder_wants(choices, {{2, Demod::Usb, false}}, plugins);
    REQUIRE(back.size() == 1);
    CHECK(back[0].plugin == "beta");
}

// Rejects starting on the receiver a mode change is about to replace, which
// the engine would refuse and which would switch the decoder off.
TEST_CASE("a plugin starts once per receiver id and waits for its mode")
{
    const SignalDecoderWant want = want_alpha();
    SignalDecoderRun run;
    CHECK_FALSE(signal_decoder_starts(want, run, live_on(0, 0)));

    SignalDecoderLive old_mode = live_on(11, 0);
    old_mode.demod = Demod::Nfm;
    CHECK_FALSE(signal_decoder_starts(want, run, old_mode));

    SignalDecoderLive replay = live_on(11, 0);
    replay.timeshift = true;
    CHECK_FALSE(signal_decoder_starts(want, run, replay));

    CHECK(signal_decoder_starts(want, run, live_on(11, 0)));
    signal_decoder_begin(run, want, live_on(11, 0));
    signal_decoder_answered(run, playing(1), 0);
    CHECK_FALSE(signal_decoder_starts(want, run, live_on(11, 0)));

    // Removed and added again: a new id, so it is started again.
    CHECK(signal_decoder_starts(want, run, live_on(12, 0)));
}

// Rejects asking a refusing engine again on every pass.
TEST_CASE("a plugin that ended is not started again until another press")
{
    SignalDecoderWant want = want_alpha();
    SignalDecoderRun run;
    signal_decoder_begin(run, want, live_on(11, 0));
    signal_decoder_ended(run, "too near the edge of the span");
    CHECK_FALSE(signal_decoder_starts(want, run, live_on(11, 0)));
    CHECK_FALSE(signal_decoder_starts(want, run, live_on(12, 0)));
    want.serial = 6;
    CHECK(signal_decoder_starts(want, run, live_on(11, 0)));

    // An answer with on false is an end too, in the engine's words.
    signal_decoder_begin(run, want, live_on(11, 0));
    SignalDecoderStatus stopped;
    stopped.fault = "the plugin was too slow";
    signal_decoder_answered(run, stopped, 0);
    CHECK(run.ended);
    CHECK(run.fault == "the plugin was too slow");
}

// Rejects a filter width change dropping the listener to the first program,
// and a retune carrying a program number to another station.
TEST_CASE("the program a plugin was playing survives a rebuild in place")
{
    const SignalDecoderWant want = want_alpha();
    SignalDecoderRun run;
    signal_decoder_begin(run, want, live_on(11, 1000));
    signal_decoder_answered(run, playing(2), 1000);

    SignalDecoderRun moved = run;
    signal_decoder_begin(run, want, live_on(12, 1000));

    // Nothing listed yet, so nothing is asked for yet.
    SignalDecoderStatus early;
    early.on = true;
    signal_decoder_answered(run, early, 1000);
    CHECK_FALSE(signal_program_due(run).has_value());
    signal_decoder_answered(run, playing(1), 1000);
    CHECK(signal_program_due(run) == std::optional<std::uint32_t>(2));
    CHECK_FALSE(signal_program_due(run).has_value());

    signal_decoder_begin(moved, want, live_on(12, 400000));
    signal_decoder_answered(moved, playing(1), 400000);
    CHECK_FALSE(signal_program_due(moved).has_value());
}

// Rejects sending one pick on every pass, and sending the one already playing.
TEST_CASE("a picked plugin program is asked for once")
{
    SignalDecoderWant want = want_alpha();
    SignalDecoderRun run;
    signal_decoder_begin(run, want, live_on(11, 0));
    signal_decoder_answered(run, playing(1), 0);

    want.program = 2;
    want.program_serial = 9;
    signal_program_taken(run, want);
    CHECK(signal_program_due(run) == std::optional<std::uint32_t>(2));
    signal_program_taken(run, want);
    CHECK_FALSE(signal_program_due(run).has_value());

    want.program = 1;
    want.program_serial = 10;
    signal_program_taken(run, want);
    CHECK_FALSE(signal_program_due(run).has_value());
}

// Rejects drawing the old receiver's station on the one that replaced it.
TEST_CASE("a plugin status is reported only for the receiver it was read from")
{
    SignalDecoderRun run;
    signal_decoder_begin(run, want_alpha(), live_on(11, 0));
    signal_decoder_answered(run, playing(1), 0);
    CHECK(signal_decoder_report(run, 11).status.locked);
    CHECK_FALSE(signal_decoder_report(run, 12).status.on);
    CHECK_FALSE(signal_decoder_report(run, 0).status.on);
}

// Rejects a late report switching off a press made after the one it answers.
TEST_CASE("a plugin that ended turns off only the press that started it")
{
    SignalDecoderReport ended;
    ended.key = 1;
    ended.serial = 5;
    ended.ended = true;
    ended.fault = "it stopped";

    SignalDecoderChoice later = switched_on(1, 6);
    CHECK(signal_decoder_report_for({ended}, later) == nullptr);
    signal_decoder_settle(later, ended);
    CHECK(later.on);

    SignalDecoderChoice same = switched_on(1, 5);
    const std::vector<SignalDecoderReport> reports = {ended};
    REQUIRE(signal_decoder_report_for(reports, same) != nullptr);
    signal_decoder_settle(same, ended);
    CHECK_FALSE(same.on);
    CHECK(same.fault == "it stopped");

    // Off, with the reason still on screen.
    const SignalDecoderView view = signal_decoder_view("alpha", &same, nullptr);
    CHECK(view.available);
    CHECK_FALSE(view.on);
    CHECK(view.fault == "it stopped");
    CHECK(view.lock_text.empty());
}

// Rejects a chooser stuck on a program the engine refused.
TEST_CASE("a picked plugin program shows until the engine has answered")
{
    SignalDecoderChoice choice = switched_on(1, 5);
    choice.program = 2;
    choice.program_serial = 9;
    SignalDecoderReport report;
    report.key = 1;
    report.serial = 5;
    report.status = playing(1);

    signal_decoder_settle(choice, report);
    CHECK(signal_decoder_view("alpha", &choice, &report).program_index == 1);

    SignalDecoderReport refused = report;
    refused.program_refused = 9;
    signal_decoder_settle(choice, refused);
    CHECK_FALSE(choice.program.has_value());
    CHECK(signal_decoder_view("alpha", &choice, &refused).program_index == 0);

    choice.program = 2;
    choice.program_serial = 10;
    report.status = playing(2);
    signal_decoder_settle(choice, report);
    CHECK_FALSE(choice.program.has_value());
    CHECK(signal_decoder_view("alpha", &choice, &report).program_index == 1);
}

// Rejects an empty name in the chooser, a separator with nothing on one side
// of it, and a newline off the air making a line taller.
TEST_CASE("the plugin lines read whole with parts missing")
{
    CHECK(signal_program_text({7, ""}) == "Program 7");
    CHECK(signal_program_text({7, " \n"}) == "Program 7");
    CHECK(signal_program_text({7, "News"}) == "News");
    CHECK(signal_track_text("Song", "Band") == "Song  \xC2\xB7  Band");
    CHECK(signal_track_text("Song", "") == "Song");
    CHECK(signal_track_text("", "Band") == "Band");
    CHECK(signal_track_text("", " ").empty());
    CHECK(signal_text_line(" a\nb ") == "a b");
}

// Rejects saying "no lock" before the decoder has answered at all, and a
// quality figure for a plugin that gives none.
TEST_CASE("the plugin lock is said in words")
{
    CHECK(signal_lock_text(SignalDecoderStatus{}) == "starting");
    SignalDecoderStatus status = playing(1);
    CHECK(signal_lock_text(status) == "locked");
    CHECK(signal_lock_detail(status).find('%') == std::string::npos);
    status.quality = 0.83F;
    CHECK(signal_lock_detail(status).find("83%") != std::string::npos);
    status.locked = false;
    CHECK(signal_lock_text(status) == "no lock");
}

// Rejects a control drawn, or left holding text, with no plugin behind it.
TEST_CASE("without a plugin the view is empty")
{
    const SignalDecoderChoice choice = switched_on(1, 5);
    SignalDecoderReport report;
    report.key = 1;
    report.serial = 5;
    report.status = playing(1);
    CHECK(signal_decoder_view("", &choice, &report) == SignalDecoderView{});
}
