// revenant-engine: the engine, headless, with the Cap'n Proto session in
// front of it.
//
// revenant-cli owns a source and a fixed set of receivers for the length of
// one command. This owns a source and serves whoever connects, which is what
// core/engine/engine.h means when it says the GUI is one client among
// several. Receivers are not configured here at all: a client adds them over
// the session, and this program never learns what they were for.
//
// Six things in here are decisions rather than transcription.
//
// WHAT THIS LINE USED TO SAY: "Five things in here are decisions rather than
// transcription." The sixth is --no-source, below.
//
// THE TOKEN IS RESOLVED BEFORE THE ENGINE IS BUILT, AND NEVER PRINTED
//
// A client holds nothing until it has passed Authenticator.login, so this
// program has to have the token before it can serve anything. It is resolved
// first, ahead of Engine::create, so that a missing folder or a token file
// somebody else can read is reported before a radio is opened and then shut
// again. The PATH is printed in the startup block and the token is not:
// stdout here is scrollback, a supervisor's log and CI output at once, and a
// secret written to any of those has left the machine. There is deliberately
// no --print-token; `type` on the file is the way to read it.
//
// THE DEFAULT PORT IS 17690, AND THE PORT IS PRINTED AND FLUSHED EITHER WAY
//
// 17690 is revenant-ui's default (ui/main.cpp, kDefaultPort), so the engine
// and the window find each other with neither naming a port. --port 0 still
// binds whatever is free, which is what a supervisor running two engines on
// one machine, or a test suite, asks for. ServerOptions::port in the library
// stays at zero for the suite's sake; the fixed number is this program's.
//
// The bound port is printed either way. An ephemeral port is unknowable to
// whoever wants to connect unless this says what it was, and stdout is block
// buffered when it is a pipe, which is precisely the case where a supervisor
// is reading for that line, so the line is flushed rather than left to arrive
// whenever the buffer happens to fill.
//
// WHAT THIS PARAGRAPH USED TO SAY: "ServerOptions::port defaults to zero,
// meaning bind whatever is free, so that two engines on one machine do not
// collide", as the reason this program's default was zero too. The collision
// is real and is what --port 0 is for; it was the wrong default for the one
// engine an operator runs beside the one window.
//
// THE SOURCE IS OPENED BEFORE THE SERVER IS CREATED
//
// Engine::set_spectrum_sink is refused until the source is open, because the
// spectrum stage is built with the rest of the coarse chain. Server::create
// installs that sink. Doing it the other way round works, since the server
// retries the install at subscribeSpectrum, but it means the first client to
// subscribe pays for a failure that was avoidable here.
//
// Under --no-source there is nothing to open first, and that is the retry's
// case rather than a new one: Server::create's install is refused and
// discarded, and the server installs the sink itself when a client's
// openSource succeeds, so a client never sees the window.
//
// --no-source SERVES AN ENGINE WITH NOTHING OPEN, AND A BARE COMMAND LINE IS
// STILL REFUSED
//
// A client that starts this program itself, which is what revenant-ui's Start
// Menu entry needs because nothing else starts it, has no URI to pass: the
// operator picks a radio in the client afterwards, and the picker calls
// Session.openSource. So the engine has to be able to bind and serve before
// anybody has named a source. The state it serves is the one
// Engine::close_source leaves, which a client already polls through between
// two sources: sourceDescriptor answers open = false, EngineInfo has a source
// rate, a grid and an epoch of zero, and subscribeSpectrum is refused until a
// source is open.
//
// A flag rather than "no URI means no source". Somebody typing
// revenant-engine at a prompt has almost always forgotten the URI, and an
// engine that silently came up serving nothing would read to them as a radio
// that does not work. The refusal names --no-source as well as --list, and
// naming both is refused too, because one of the two is a mistake and this
// program cannot tell which.
//
// TEARDOWN ORDER IS server.h's, SPELLED OUT RATHER THAN DERIVED
//
// The server holds the engine's spectrum sink and a thread that fans frames
// out to subscribers, so the engine has to outlive it. stop() is therefore
// called explicitly: stop the engine, stop the server, then destroy either.
// Leaving that to the order two locals were declared in is correct today and
// is one edit away from not being.
//
// THE CONSOLE HANDLER IS tools/cli/main.cpp's, FOR ITS REASONS
//
// Windows terminates the process the moment a close, logoff or shutdown
// handler returns, and this one holds a radio open. So those three block
// until teardown says it has finished; Ctrl-C and Ctrl-Break let the process
// keep running and return at once. The lock around the engine pointer is what
// makes the handler's injected thread safe against the main thread destroying
// the engine underneath it, because unregistering a handler does not wait for
// one that is already inside.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/capture/limits.h"
#include "core/dsp/types.h"
#include "core/decode/signal_decoder_plugin.h"
#include "core/decode/vocoder_plugin.h"
#include "core/engine/engine.h"
#include "core/plugin/engine_plugin.h"
#include "core/error.h"
#include "core/rpc/server.h"
#include "core/source/capabilities.h"
#include "core/source/registry.h"
#include "core/transcribe/model_store.h"
#include "core/transcribe/transcriber.h"
#include "core/transcribe/whisper_runner.h"

namespace {

using revenant::Error;
using revenant::Expected;
using revenant::Status;
using revenant::fail;
using revenant::with_context;

namespace capture = revenant::capture;
namespace dsp = revenant::dsp;
namespace engine = revenant::engine;
namespace rpc = revenant::rpc;
namespace decode = revenant::decode;
namespace plugin = revenant::plugin;
namespace source = revenant::source;
namespace transcribe = revenant::transcribe;

using dsp::Hertz;
using dsp::SampleRate;

// One grammar for a frequency, in one place. core/source/registry.h owns the
// text layer of a source for the reason it gives there, and --audio-rate here
// has to accept what a URI's rate= accepts.
using source::parse_frequency;

// ---------------------------------------------------------------------------
// Numbers in and numbers out
// ---------------------------------------------------------------------------

[[nodiscard]] Expected<double> parse_real(std::string_view text, std::string_view what)
{
    double value = 0.0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    // from_chars rather than strtod: strtod honours the C locale, so on a
    // machine set to a comma decimal separator "0.5" would parse as 0.
    const auto result = std::from_chars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        return fail(std::format("{} '{}' is not a number", what, text));
    }
    return value;
}

[[nodiscard]] Expected<std::int64_t> parse_integer(std::string_view text, std::string_view what)
{
    std::int64_t value = 0;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        return fail(std::format("{} '{}' is not a whole number", what, text));
    }
    return value;
}

// Range-checked at the point of parsing rather than where the value is used.
// A port of 70000 silently becoming 4464 is a server listening somewhere
// nobody asked for, and the only place that can still be reported as a usage
// error is here.
[[nodiscard]] Expected<std::int64_t> parse_bounded(std::string_view text, std::string_view what,
                                                   std::int64_t low, std::int64_t high)
{
    auto value = parse_integer(text, what);
    if (!value) {
        return value;
    }
    if (*value < low || *value > high) {
        return fail(std::format("{} {} is outside {} to {}", what, *value, low, high));
    }
    return *value;
}

// Cores, for the two signal identification budgets.
//
// Above zero and at most the threads the budget holds: one for the detector,
// the probe pool's finishing threads for the probes. A thread cannot take more
// than one core, so more than that would read as a promise the bucket cannot
// keep.
// Zero is refused rather than taken as "off", because a bucket that never
// refills starts nothing and the thing it holds would sit there looking idle.
// Each flag's own message says what off is spelled as. from_chars reads "nan"
// and "inf" as numbers, and the comparison below is written so both fail it.
[[nodiscard]] Expected<double> parse_core_share(std::string_view text, std::string_view what,
                                                std::string_view off_hint,
                                                std::uint32_t threads = 1)
{
    auto value = parse_real(text, what);
    if (!value) {
        return value;
    }
    if (!(*value > 0.0 && *value <= static_cast<double>(threads))) {
        return fail(std::format("{} {} is not above 0 and at most {}. It is cores, such as 0.25 "
                                "for a quarter of one, and the budget holds {} thread{}, which "
                                "cannot use more than that many cores. {}",
                                what, text, threads, threads, threads == 1 ? "" : "s",
                                off_hint));
    }
    return *value;
}

// Decode lanes the server may be asked for. Every lane is a thread above normal
// priority, core/thread_role.h's listening class, so lanes past the processors
// a machine has take time from the display and signal identification rather
// than giving decoding more. Sixteen is the physical core count of the Ryzen 9
// 7950X docs/rpc.md measured on, and eight times the two it measured with.
constexpr std::int64_t kMaxDecodeLanes = 16;

// Display only. Every decision is made on the integer.
[[nodiscard]] std::string format_hz(double hertz)
{
    if (std::abs(hertz) >= 1'000'000.0) {
        return std::format("{:.6f} MHz", hertz / 1e6);
    }
    if (std::abs(hertz) >= 1'000.0) {
        return std::format("{:.3f} kHz", hertz / 1e3);
    }
    return std::format("{:.3f} Hz", hertz);
}

// ---------------------------------------------------------------------------
// The command line
// ---------------------------------------------------------------------------

// The port revenant-ui connects to when it is told nothing. Stated here and in
// ui/main.cpp, which is a separate CMake project that shares no header with
// this one; the usage text below prints this constant so the two cannot drift
// apart without one of them being edited on purpose.
constexpr std::uint16_t kDefaultPort = 17690;

struct Options {
    std::string uri;

    // Serve with no source open and wait for a client's openSource. See the
    // note at the top of the file for why an empty uri alone does not mean
    // this.
    bool no_source = false;

    // Speech to text on from the start, for a headless engine. A client turns
    // it on and off with Session.setTranscription either way.
    bool transcribe = false;

    std::string bind = "127.0.0.1";

    // revenant-ui's default, so the two meet without either being told a
    // port. Zero binds an ephemeral one, for a second engine on the same
    // machine or a test; a second engine left at this default fails to bind
    // and says so, which is the right answer for an operator who did not
    // mean to start two. The bound port is printed either way.
    std::uint16_t port = kDefaultPort;

    // Empty asks core/rpc/token.h for %LOCALAPPDATA%\Revenant\rpc-token.
    // Named when the engine runs as a service, where that path resolves
    // inside C:\Windows\System32\config\systemprofile and the operator's
    // client cannot read it.
    std::string token_file;

    // Mint over whatever is there, rather than loading it.
    bool new_token = false;

    // Where each device's calibration is kept. Empty puts calibration.txt
    // beside the token, so an engine given its own token file for a service
    // or a test keeps its calibration there too rather than in the
    // operator's profile.
    std::string calibration_file;

    // Where engine plugins are loaded from, empty for "plugins" beside the
    // executable, and the switch that loads none. docs/plugins.md.
    std::string plugin_dir;
    bool no_plugins = false;

    // EngineConfig::capture, the same flags and grammar as revenant-cli's.
    std::string capture_root;
    std::optional<capture::SegmentLimit> capture_segment;
    std::uint64_t capture_retain = 0;
    double capture_max_age = 0.0;

    // Zero is "work it out from the source rate", which is what the engine
    // does with EngineConfig::channels at zero. See default_channel_count in
    // core/engine/engine.cpp: 64 is a good grid at 20 MS/s and an unusable
    // one at 2.4 MS/s, where it leaves a broadcast FM receiver clamped to a
    // fraction of the passband it asked for.
    std::uint32_t channels = 0;
    std::uint32_t taps_per_branch = 17;
    SampleRate audio_rate = 48'000;
    int gpu = -1;
    double ring_seconds = 8.0;
    std::size_t block_samples = 65'536;
    bool block_samples_named = false;
    double pace = 0.0;

    // Points per coarse channel in the full-span transform, or zero for no
    // spectrum stage at all. On by default here and off by default in the
    // engine, because a client that connects to this is a display: the whole
    // reason it is a separate process is that it draws.
    std::uint32_t spectrum_points = 2048;

    // Points in a per-receiver passband transform, or zero for no passband
    // stage. On by default here for the same reason the spectrum is: a
    // client connecting to this is a display, and the passband is the
    // surface a filter is dragged over. It costs nothing until a client
    // subscribes, because the stage is per receiver and opt in.
    std::uint32_t passband_points = 512;

    // Probe receivers, EngineConfig::probe_receivers. Sixteen by default; they
    // are what labels a detection for a client's span, and a display is what
    // connects to this. Zero builds no pool, and every detection then crosses
    // the wire unlabelled. docs/detection.md has the standing GPU cost: four
    // at the floor bucket on a 2.4 MS/s grid is 1.6 ms of GPU a second.
    //
    // WHAT THIS USED TO BE: four, until the owner gave detection two cores on
    // 2026-11-03. Four probes at a 2 s dwell labelled two or three of twenty
    // detections in the first 90 s of a cold engine. Sixteen is the pool's
    // ceiling, kMaxProbeReceivers, and the worker measured 52 to 59 percent of
    // one core at sixteen, inside the two finishing threads' budget;
    // docs/detection.md has the measurement of this change.
    std::uint32_t probes = 16;

    // EngineConfig::spectrum_rows_per_second. Thirty, the rate ui/main.cpp
    // gives for a waterfall that reads as live; it changes nothing on a
    // dongle at 2.4 MS/s, which already makes 36.6 a second in 65536-sample
    // blocks, and turns a 96 kS/s recording's 1.46 into 30.
    double rows_per_second = 30.0;

    // The CPU budgets docs/rpc.md sized under "Threading": the most of one
    // core the detector's lane averages, ServerOptions::detector_cpu_budget,
    // and the most the probe worker averages, EngineConfig::probe_cpu_budget.
    // Past its budget the lane sheds frames and the worker starts its next
    // probe later. Empty keeps the library's default, which is read from the
    // library rather than restated so the two cannot drift; set means the
    // operator named one, which the cross-checks in main() need to know.
    std::optional<double> detector_cpu;
    std::optional<double> probe_cpu;

    // ServerOptions::decode_lanes: the threads that run every decoder, every
    // P25 voice stream and RDS, each receiver's route pinned to one.
    std::uint32_t decode_lanes = rpc::ServerOptions{}.decode_lanes;

    std::optional<float> spectrum_floor_db;
    std::optional<float> spectrum_ceiling_db;

    // Seconds of source time. Zero serves until the source ends or Ctrl-C.
    double duration = 0.0;

    bool list = false;
    bool quiet = false;
    bool help = false;
    long status_ms = 2000;
};

void print_usage()
{
    std::print(
        "revenant-engine: serve one engine over Cap'n Proto\n"
        "\n"
        "Usage: revenant-engine <source-uri> [options]\n"
        "       revenant-engine --no-source [options]\n"
        "\n"
        "Receivers are not configured here. A client adds, retunes and removes\n"
        "them over the session, and subscribes to the full-span spectrum; see\n"
        "core/rpc/revenant.capnp for what the session offers.\n"
        "\n"
        "Serving:\n"
        "  --no-source         Serve with no source open, in place of a URI. A client\n"
        "                      opens one with Session.openSource, which is what\n"
        "                      revenant-ui's source picker calls, and can close it\n"
        "                      and open another. Serves until Ctrl-C, including\n"
        "                      after a recording a client opened has played out.\n"
        "  --bind <address>    Interface to listen on, default 127.0.0.1. A client has\n"
        "                      to present the token below, but this wire is plaintext,\n"
        "                      so a token crossing a network is readable and replayable\n"
        "                      by anything on the path. Off loopback still means a\n"
        "                      tunnel; binding elsewhere prints a warning saying so.\n"
        "  --port <n>          Port, default {}, which is where revenant-ui looks when\n"
        "                      it is told nothing. 0 binds whatever is free, for a\n"
        "                      second engine on this machine. The bound port is\n"
        "                      printed on startup either way.\n"
        "  --token-file <path> Where the pre-shared token lives. Default is\n"
        "                      %LOCALAPPDATA%\\Revenant\\rpc-token, which is minted on\n"
        "                      first run readable only by you and SYSTEM. Name a path\n"
        "                      when this runs as a service, because LocalSystem's local\n"
        "                      app data is not somewhere your client can read.\n"
        "                      The path is printed on startup and the token never is;\n"
        "                      run `type` on the file when you need the bytes.\n"
        "  --calibration-file <path>\n"
        "                      Where each device's frequency correction, DC removal\n"
        "                      and I/Q correction are kept, by serial. Default is\n"
        "                      calibration.txt beside the token file. See\n"
        "                      docs/calibration.md.\n"
        "  --plugin-dir <path> Load engine plugins from this folder. Default is\n"
        "                      plugins beside the executable. See docs/plugins.md.\n"
        "  --no-plugins        Load no engine plugins.\n"
        "  --new-token         Mint a fresh token over the existing file.\n"
        "                      ROTATING DOES NOT DISCONNECT ANYBODY. A session already\n"
        "                      granted is a capability and capabilities do not\n"
        "                      re-check, so rotating because a token leaked means\n"
        "                      restarting the engine to kill the sessions the leak\n"
        "                      already bought.\n"
        "\n"
        "Engine:\n"
        "  --channels <n>      Channelizer channel count, a power of two. The default\n"
        "                      is chosen from the source rate so that one channel can\n"
        "                      carry a 200 kHz broadcast FM receiver wherever it\n"
        "                      lands: 64 at 20 MS/s, 8 at 2.4 MS/s. Naming a count\n"
        "                      pins it. More channels is a finer waterfall and a\n"
        "                      narrower widest receiver, and the two trade directly.\n"
        "  --taps <n>          Taps per polyphase branch, default 17.\n"
        "  --audio-rate <hz>   Default 48000. A receiver may ask for its own.\n"
        "  --gpu <n>           Device index, default -1, which honours\n"
        "                      REVENANT_GPU_INDEX. See revenant-devices.\n"
        "  --ring-seconds <x>  Capture history the device ring holds, default 8.\n"
        "                      Shrunk to fit the device; what was achieved is printed.\n"
        "  --block-samples <n> Samples uploaded per submission, default 65536, grown\n"
        "                      for a fast source so the spectrum draws no more rows\n"
        "                      than are seen. Naming one keeps it exactly. Smaller is\n"
        "                      more spectrum frames a second and more submissions.\n"
        "  --pace <x>          Deliver at x times realtime, default 0 for unthrottled.\n"
        "                      A live radio sets its own rate and ignores this. A file\n"
        "                      or synthetic source served to a live display wants 1.\n"
        "                      A file URI's own pace= wins, and a file a client\n"
        "                      opens plays at 1 unless its URI says otherwise.\n"
        "\n"
        "Spectrum:\n"
        "  --spectrum <n>      Points per coarse channel in the full-span transform,\n"
        "                      default 2048, a power of two. The frame is then\n"
        "                      channels*n/2 bins wide.\n"
        "  --no-spectrum       Build no spectrum stage. subscribeSpectrum then fails\n"
        "                      with the engine's reason rather than returning a\n"
        "                      subscription that never produces a frame.\n"
        "  --passband <n>      Points in a per-receiver passband transform, default\n"
        "                      512, a power of two. Costs nothing until a client\n"
        "                      subscribes to one: the stage is per receiver and\n"
        "                      opt in.\n"
        "  --no-passband       Build no passband stage. subscribePassband then fails\n"
        "                      with the engine's reason and the detail display in a\n"
        "                      client has nothing to draw.\n"
        "  --rows <n>          The fewest spectrum rows a second of source, default 30.\n"
        "                      A source too slow for that many in its blocks gets\n"
        "                      smaller ones, so a 96 kS/s recording draws 30 rows a\n"
        "                      second rather than 1.5. 0 is one row per block.\n"
        "  --probes <n>        Probe receivers the engine places on detections to\n"
        "                      label them, default 16, at most 16. 0 builds none and\n"
        "                      every detection is sent unlabelled.\n"
        "  --spectrum-floor <dbfs>\n"
        "  --spectrum-ceiling <dbfs>\n"
        "                      Hold one or both ends of the colour map still. Both\n"
        "                      track the signal otherwise, which is right almost\n"
        "                      always; pin them when two captures have to be compared.\n"
        "\n"
        "Signal identification and decoding:\n"
        "  --detector-cpu <x>  The most of one core the wideband detector and tier two\n"
        "                      average, default {}. A share above 0 and at most 1. Past\n"
        "                      it the detector's lane sheds spectrum frames rather than\n"
        "                      fall behind. Needs the spectrum stage.\n"
        "  --probe-cpu <x>     The cores the probe pool's two finishing threads average\n"
        "                      characterising and identifying what the probes collect,\n"
        "                      default {}. Above 0 and at most 2. Past it the\n"
        "                      next probe starts later. Needs probes; --probes 0 is how\n"
        "                      to run without them.\n"
        "  --decode-lanes <n>  Threads that run every decoder, every P25 voice stream\n"
        "                      and RDS, default {}, 1 to {}. Each receiver's decoding is\n"
        "                      pinned to one lane, so one that falls behind holds up\n"
        "                      only the receivers sharing its lane. Lanes run above\n"
        "                      normal priority.\n"
        "\n"
        "Capture:\n"
        "  --capture <dir>     Keep the raw stream as rolling SigMF segments under dir,\n"
        "                      annotated with what the detector found. Every source a\n"
        "                      client opens is captured, each as its own stream.\n"
        "  --capture-segment <size|secs>\n"
        "                      Close a segment past this size, default 256M, or past\n"
        "                      this many seconds when it ends in s, such as 60s.\n"
        "  --capture-retain <size>\n"
        "                      Delete the oldest segments to stay under this, such as\n"
        "                      50G. Default keeps everything.\n"
        "  --capture-max-age <age>\n"
        "                      Delete segments older than this, such as 24h or 7d.\n"
        "\n"
        "Run:\n"
        "  --duration <sec>    Stop after this many seconds of source time. Accepts a\n"
        "                      fraction. Omitted serves until the source ends or\n"
        "                      Ctrl-C. With --no-source it counts whichever source a\n"
        "                      client has open, from that source's first sample.\n"
        "  --status-ms <n>     Status interval, default 2000. One line per interval\n"
        "                      rather than a line redrawn in place, because this\n"
        "                      program's stdout is usually a log.\n"
        "  --quiet             No periodic status line.\n"
        "  --transcribe        Turn speech to text on at startup, for every receiver\n"
        "                      that makes speech. The model is downloaded the first\n"
        "                      time, into %LOCALAPPDATA%\\Revenant\\models.\n"
        "  --list              List sources and exit.\n"
        "  -h, --help          This.\n"
        "\n"
        "Exit codes: 0 finished cleanly, 1 an error, 2 bad usage.\n"
        "\n"
        "Examples:\n"
        "  revenant-engine \"synthetic:wideband?rate=2400000&emitters=8&seed=4242\" \\\n"
        "      --pace 1\n"
        "  revenant-engine \"rtlsdr://0?freq=162.550M&rate=2400000\" --port 47000\n"
        "  revenant-engine --no-source\n",
        kDefaultPort, rpc::ServerOptions{}.detector_cpu_budget,
        engine::EngineConfig{}.probe_cpu_budget, rpc::ServerOptions{}.decode_lanes,
        kMaxDecodeLanes);
}

[[nodiscard]] Expected<Options> parse_options(int argc, char** argv)
{
    Options options;

    const auto value_of = [&](int& i, std::string_view name, std::string_view inline_value,
                              bool has_inline) -> Expected<std::string> {
        if (has_inline) {
            return std::string(inline_value);
        }
        if (i + 1 >= argc) {
            return fail(std::format("{} needs a value", name));
        }
        ++i;
        return std::string(argv[i]);
    };

    for (int i = 1; i < argc; ++i) {
        std::string_view arg{argv[i]};

        std::string_view inline_value;
        bool has_inline = false;
        if (arg.starts_with("--")) {
            if (const auto equals = arg.find('='); equals != std::string_view::npos) {
                inline_value = arg.substr(equals + 1);
                has_inline = true;
                arg = arg.substr(0, equals);
            }
        }

        if (arg == "-h" || arg == "--help") {
            options.help = true;
            return options;
        }
        if (arg == "--list") {
            options.list = true;
            continue;
        }
        if (arg == "--quiet") {
            options.quiet = true;
            continue;
        }
        if (arg == "--no-source") {
            options.no_source = true;
            continue;
        }
        if (arg == "--transcribe") {
            options.transcribe = true;
            continue;
        }
        if (arg == "--no-spectrum") {
            options.spectrum_points = 0;
            continue;
        }

        if (arg == "--bind") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            if (text->empty()) {
                return fail("--bind needs an address");
            }
            options.bind = *text;
            continue;
        }

        if (arg == "--port") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 0, 65'535);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.port = static_cast<std::uint16_t>(*number);
            continue;
        }

        if (arg == "--token-file") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            if (text->empty()) {
                return fail("--token-file needs a path");
            }
            options.token_file = *text;
            continue;
        }

        if (arg == "--calibration-file") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            if (text->empty()) {
                return fail("--calibration-file needs a path");
            }
            options.calibration_file = *text;
            continue;
        }

        if (arg == "--plugin-dir") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            if (text->empty()) {
                return fail("--plugin-dir needs a path");
            }
            options.plugin_dir = *text;
            continue;
        }

        if (arg == "--no-plugins") {
            options.no_plugins = true;
            continue;
        }

        if (arg == "--new-token") {
            options.new_token = true;
            continue;
        }

        if (arg == "--channels") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 2, 65'536);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.channels = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--taps") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 1, 1'024);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.taps_per_branch = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--audio-rate") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto rate = parse_frequency(*text, "--audio-rate");
            if (!rate) {
                return std::unexpected(rate.error());
            }
            if (*rate <= 0) {
                return fail("--audio-rate must be above zero");
            }
            options.audio_rate = *rate;
            continue;
        }

        if (arg == "--gpu") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, -1, 255);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.gpu = static_cast<int>(*number);
            continue;
        }

        if (arg == "--ring-seconds") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_real(*text, arg);
            if (!number) {
                return std::unexpected(number.error());
            }
            if (*number <= 0.0) {
                return fail("--ring-seconds must be above zero");
            }
            options.ring_seconds = *number;
            continue;
        }

        if (arg == "--block-samples") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 256, 1 << 24);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.block_samples = static_cast<std::size_t>(*number);
            options.block_samples_named = true;
            continue;
        }

        if (arg == "--pace") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_real(*text, arg);
            if (!number) {
                return std::unexpected(number.error());
            }
            if (*number < 0.0) {
                return fail("--pace cannot be negative. Zero is unthrottled");
            }
            options.pace = *number;
            continue;
        }

        if (arg == "--rows") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 0, 1000);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.rows_per_second = static_cast<double>(*number);
            continue;
        }

        if (arg == "--probes") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 0, engine::kMaxProbeReceivers);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.probes = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--detector-cpu") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto share = parse_core_share(
                *text, arg, "The detector costs nothing until a client asks for detections.");
            if (!share) {
                return std::unexpected(share.error());
            }
            options.detector_cpu = *share;
            continue;
        }

        if (arg == "--probe-cpu") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto share = parse_core_share(*text, arg, "--probes 0 is how to run without probes.",
                                          engine::EngineConfig{}.probe_threads);
            if (!share) {
                return std::unexpected(share.error());
            }
            options.probe_cpu = *share;
            continue;
        }

        if (arg == "--decode-lanes") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 1, kMaxDecodeLanes);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.decode_lanes = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--spectrum") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 2, 65'536);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.spectrum_points = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--passband") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 2, 8'192);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.passband_points = static_cast<std::uint32_t>(*number);
            continue;
        }

        if (arg == "--no-passband") {
            options.passband_points = 0;
            continue;
        }

        if (arg == "--spectrum-floor" || arg == "--spectrum-ceiling") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_real(*text, arg);
            if (!number) {
                return std::unexpected(number.error());
            }
            if (arg == "--spectrum-floor") {
                options.spectrum_floor_db = static_cast<float>(*number);
            } else {
                options.spectrum_ceiling_db = static_cast<float>(*number);
            }
            continue;
        }

        if (arg == "--duration") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_real(*text, arg);
            if (!number) {
                return std::unexpected(number.error());
            }
            if (*number <= 0.0) {
                return fail("--duration must be above zero");
            }
            options.duration = *number;
            continue;
        }

        if (arg == "--status-ms") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            auto number = parse_bounded(*text, arg, 10, 3'600'000);
            if (!number) {
                return std::unexpected(number.error());
            }
            options.status_ms = static_cast<long>(*number);
            continue;
        }

        if (arg == "--capture" || arg == "--capture-segment" || arg == "--capture-retain" ||
            arg == "--capture-max-age") {
            auto text = value_of(i, arg, inline_value, has_inline);
            if (!text) {
                return std::unexpected(text.error());
            }
            if (arg == "--capture") {
                if (text->empty()) {
                    return fail("--capture takes a directory to write segments under");
                }
                options.capture_root = *text;
            } else if (arg == "--capture-segment") {
                auto limit = capture::parse_segment_limit(*text, arg);
                if (!limit) {
                    return std::unexpected(limit.error());
                }
                options.capture_segment = *limit;
            } else if (arg == "--capture-retain") {
                auto bytes = capture::parse_capture_size(*text, arg);
                if (!bytes) {
                    return std::unexpected(bytes.error());
                }
                options.capture_retain = *bytes;
            } else {
                auto seconds = capture::parse_capture_duration(*text, arg);
                if (!seconds) {
                    return std::unexpected(seconds.error());
                }
                options.capture_max_age = *seconds;
            }
            continue;
        }

        if (arg.starts_with("-")) {
            return fail(std::format("unknown option '{}'", arg));
        }
        if (!options.uri.empty()) {
            return fail(std::format("'{}' is a second source URI; this serves one engine",
                                    arg));
        }
        options.uri = std::string(arg);
    }

    if (options.capture_root.empty() &&
        (options.capture_segment || options.capture_retain != 0 || options.capture_max_age != 0.0)) {
        return fail("--capture-segment, --capture-retain and --capture-max-age shape a capture, "
                    "and there is none without --capture <dir>");
    }

    return options;
}

// ---------------------------------------------------------------------------
// Ctrl-C
// ---------------------------------------------------------------------------

// tools/cli/main.cpp's handler, and its reasoning holds unchanged here: the
// handler runs on a thread the OS injects, so the engine is reached under a
// lock and nothing else is touched. Engine::stop() is safe from any thread.
//
// THE LOCK IS NOT DECORATION. Unregistering a handler does not wait for one
// already running, so without it the injected thread can load the engine
// pointer, be descheduled while the main thread finishes tearing down, and
// then make a virtual call through a freed vtable.
std::mutex g_engine_lock;
engine::Engine* g_engine = nullptr;

// Set whenever this process asked the engine to stop, by Ctrl-C or by
// --duration. The graph reports its own cancellation as a failed run, which is
// right for it and wrong here: a stop we asked for and got is a clean finish.
std::atomic<bool> g_stop_requested{false};

// Signalled once the server is stopped and the device is released.
//
// CTRL_C_EVENT and CTRL_BREAK_EVENT let the process keep running, so the
// handler returns and the main thread unwinds normally. The other three do
// not: Windows terminates the process the moment a close, logoff or shutdown
// handler returns, which would leave the radio open and every connected
// client's socket to be reaped by the OS. Windows allows about five seconds
// for a close before killing the process anyway, so the wait is bounded below
// that.
HANDLE g_teardown_done = nullptr;

constexpr DWORD kTeardownWaitMs = 4000;

BOOL WINAPI console_handler(DWORD event)
{
    bool terminating = false;
    switch (event) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT: break;
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT: terminating = true; break;
        default: return FALSE;
    }

    {
        const std::lock_guard<std::mutex> guard(g_engine_lock);
        if (g_engine == nullptr) {
            return FALSE;
        }
        g_stop_requested.store(true, std::memory_order_release);
        static_cast<void>(g_engine->stop());
    }

    if (terminating && g_teardown_done != nullptr) {
        static_cast<void>(WaitForSingleObject(g_teardown_done, kTeardownWaitMs));
    }
    return TRUE;
}

// ---------------------------------------------------------------------------
// What gets printed before anything is served
// ---------------------------------------------------------------------------

void print_engine_block(const engine::Engine& eng)
{
    const engine::EngineInfo& info = eng.info();
    const source::SourceCapabilities& caps = eng.source_capabilities();

    std::println("");
    std::println("device      {}", info.device.describe());

    // --no-source. Every line below describes a source, and on an engine with
    // none each one would print a zero that reads as a measurement: a grid of
    // M=0, a ring of 0 samples, and "spectrum none. subscribeSpectrum will be
    // refused", which is false the moment a client opens something. None of
    // it is printed again when a client does, because the session reports all
    // of it and this block is the command line's.
    if (!eng.has_source()) {
        std::println("source      none. A client opens one with Session.openSource");
        return;
    }

    std::println("source      {}", caps.uri);
    std::println("            {}, {} S/s", caps.display_name, info.source_rate);
    if (info.source_center != 0) {
        std::println("            baseband DC at {}",
                     format_hz(static_cast<double>(info.source_center)));
    }
    std::println("grid        M={} D={} taps/branch={}", info.grid.channels,
                 info.grid.decimation, info.grid.taps_per_branch);
    std::println("            channel {} S/s, spacing {}", info.channel_rate,
                 format_hz(static_cast<double>(info.channel_spacing)));

    // The number an operator needs before they click on anything, and the
    // one the grid line does not say. A receiver landing anywhere is
    // guaranteed one spacing; one landing on a channel centre gets the whole
    // channel rate. Anything wider is clamped, and on an FM mode a clamp is
    // not a narrower receiver but a broken one.
    std::println("            widest receiver {} anywhere, {} on a channel centre",
                 format_hz(static_cast<double>(info.channel_spacing)),
                 format_hz(static_cast<double>(info.channel_rate)));

    const std::uint32_t would_choose = engine::default_channel_count(info.source_rate);
    if (info.grid.channels > would_choose &&
        info.channel_spacing < engine::kWidestReceiverHz) {
        // The block above is buffered and this is not, so it is flushed
        // first: a warning that appears above the grid line it is about
        // reads as being about something else.
        std::fflush(stdout);
        std::println(
            stderr,
            "warning: a {} channel grid on a {} S/s source leaves one channel {} wide, so a "
            "receiver asking for more than that is clamped. A {} Hz broadcast FM receiver is "
            "the case this bites, and on the FM modes the engine now REFUSES the placement "
            "rather than narrowing it: a discriminator fed a truncated signal produces the "
            "wrong audio rather than narrow audio, at full strength. So clicking a broadcast "
            "station on this grid will not open a receiver at all. --channels {} is what "
            "this source rate chooses on its own{}",
            info.grid.channels, info.source_rate,
            format_hz(static_cast<double>(info.channel_spacing)), engine::kWidestReceiverHz,
            would_choose,
            // THE LAST SENTENCE USED TO READ AS THOUGH THE OPERATOR CHOSE THE
            // COUNT, and since the resolution request started widening the grid
            // that is often false: an HF recording opens on 256 channels
            // nobody typed. Offering --channels 8 as the fix there is offering
            // to undo a choice the engine made for a stated reason, which is
            // the coarse grid the request exists to avoid.
            //
            // The clamp reason is what says which happened, and it is now
            // printed in the block above. This points at it rather than
            // restating it, because the engine's own sentence names the signal
            // width and the basis and this warning has neither.
            info.ring.clamped && !info.ring.clamp_reason.empty()
                ? ", and the line under the ring above says whether that is what "
                  "happened or whether the source asked for this grid."
                : ".");
    }

    if (info.spectrum.enabled()) {
        std::println("spectrum    {} channels x {} points, {} bins across the span",
                     info.spectrum.channels, info.spectrum.transform, info.spectrum.bins);
        std::println("            {} per bin, bin zero at {}",
                     format_hz(info.spectrum.bin_width_hz()),
                     format_hz(info.spectrum.bin_zero_hz()));
        if (info.block_samples != 0) {
            std::println("            {:.1f} rows a second of source, {} samples a block, {} "
                         "frames in flight",
                         static_cast<double>(info.source_rate) /
                             static_cast<double>(info.block_samples),
                         info.block_samples, info.frames_in_flight);
        }
    } else {
        std::println("spectrum    none. subscribeSpectrum will be refused");
    }

    std::println("ring        {} samples, {:.2f} s retained", info.ring.capacity_samples,
                 info.ring.seconds_retained);

    // WHAT THE ENGINE BUILT THAT NOBODY ASKED FOR, and until now this program
    // dropped it.
    //
    // EngineInfo::ring.clamp_reason is the one field in EngineInfo that can
    // carry a sentence, which is why a reduced channel count, a reduced block
    // size and a widened grid all ride out in it. It is not ring trivia,
    // despite the field name, and printing the two ring numbers above without
    // it left an operator looking at a geometry they did not choose with
    // nothing on screen saying why.
    //
    // It bites hardest on the widening the resolution request now does: an HF
    // recording opens on 256 channels where the rate alone would have picked 8,
    // and the sentence explaining that is the only thing between the operator
    // and the warning below, which reads as though they chose it.
    if (info.ring.clamped && !info.ring.clamp_reason.empty()) {
        std::println("            {}", info.ring.clamp_reason);
    }
}

[[nodiscard]] Status list_sources()
{
    auto described = source::describe_sources();
    if (!described) {
        return std::unexpected(with_context(described.error(), "listing sources"));
    }

    for (const source::SourceCapabilities& caps : *described) {
        std::println("{}", caps.uri);
        std::println("  {}  ({} backend)", caps.display_name, caps.backend);
        if (!caps.available()) {
            std::println("  UNAVAILABLE     {}", caps.unavailable);
        }
    }
    return {};
}

// ---------------------------------------------------------------------------
// Serving
// ---------------------------------------------------------------------------

// Loopback in the only two spellings a bind address can have here, because
// the warning has to fire for a LAN address and must not fire for the
// default. parseAddress accepts a hostname too, so this is a check on what
// was asked for rather than on what was resolved; anything it does not
// recognise gets the warning, which is the safe direction.
[[nodiscard]] bool is_loopback(std::string_view address)
{
    return address == "127.0.0.1" || address == "::1" || address == "localhost";
}

// The token, before the engine is built, so a token problem is reported
// before a device is opened.
//
// The path is printed by the caller and the token never is. stdout here is
// scrollback, a supervisor's log and CI output all at once, and a secret
// written to any of those has left the machine. An operator who needs the
// bytes runs `type` on the file, which is why there is no --print-token.
[[nodiscard]] Expected<std::pair<std::string, rpc::Token>> resolve_token(const Options& options)
{
    std::string path = options.token_file;
    if (path.empty()) {
        auto resolved = rpc::default_token_path();
        if (!resolved) {
            return std::unexpected(resolved.error());
        }
        path = std::move(*resolved);
    }

    auto token = options.new_token ? rpc::rotate_token(path) : rpc::load_or_mint_token(path);
    if (!token) {
        return std::unexpected(token.error());
    }
    return std::pair<std::string, rpc::Token>{std::move(path), *token};
}

[[nodiscard]] Status serve(const Options& options)
{
    auto token = resolve_token(options);
    if (!token) {
        return std::unexpected(with_context(token.error(), "preparing the RPC token"));
    }

    engine::EngineConfig config;
    config.gpu_index = options.gpu;
    config.ring_seconds = options.ring_seconds;
    config.channels = options.channels;
    config.taps_per_branch = options.taps_per_branch;
    config.audio_rate = options.audio_rate;
    config.block_samples = options.block_samples;
    config.block_samples_named = options.block_samples_named;
    config.pace = options.pace;
    config.spectrum_transform = options.spectrum_points;
    config.spectrum_rows_per_second = options.rows_per_second;
    config.passband_transform = options.passband_points;
    config.spectrum_floor_db = options.spectrum_floor_db;
    config.spectrum_ceiling_db = options.spectrum_ceiling_db;
    config.calibration_path = options.calibration_file.empty()
                                  ? (std::filesystem::path(token->first).parent_path() /
                                     "calibration.txt")
                                        .string()
                                  : options.calibration_file;

    // The pool is built with the graph, so before the engine exists. It labels
    // only what the spectrum stage detects, so it is not asked for without one.
    config.probe_receivers = options.spectrum_points != 0 ? options.probes : 0;
    config.probe_cpu_budget = options.probe_cpu.value_or(config.probe_cpu_budget);

    if (!options.capture_root.empty()) {
        engine::EngineConfig::Capture capture_config;
        capture_config.root = options.capture_root;
        if (options.capture_segment) {
            capture_config.max_segment_bytes = options.capture_segment->bytes;
            capture_config.max_segment_seconds = options.capture_segment->seconds;
        }
        capture_config.retention_bytes = options.capture_retain;
        capture_config.retention_max_age_ns =
            static_cast<std::int64_t>(options.capture_max_age * 1e9);
        config.capture = capture_config;
    }

    auto created = engine::Engine::create(config);
    if (!created) {
        return std::unexpected(with_context(created.error(), "building the engine"));
    }
    engine::Engine& eng = **created;

    // Before the server, per the note at the top: the spectrum stage is built
    // when the source is opened, and Server::create installs the sink. Not at
    // all under --no-source, which main() has already checked came without a
    // URI.
    if (!options.no_source) {
        if (auto opened = eng.open_source(options.uri); !opened) {
            return std::unexpected(with_context(opened.error(), "opening the source"));
        }
    }

    print_engine_block(eng);

    // stdout is block buffered when it is a pipe and stderr never is, so a
    // warning written next would otherwise appear above the block it is
    // about. Both of them are read together by whoever is looking at a
    // console or a log.
    std::fflush(stdout);

    // A DEMAND SOURCE WITH NO PACE AND A SOURCE THAT CANNOT KEEP UP LOOK
    // IDENTICAL FROM OUTSIDE, AND THIS IS THE ONLY PLACE THAT KNOWS WHICH
    // WAS ASKED FOR.
    //
    // Unthrottled is the right default for a recorder and for every test:
    // there is no throttle anywhere, only the graph's blocking reserve, and
    // a capture retired as fast as the GPU manages is what an offline run
    // wants. It is the wrong default the moment somebody is listening,
    // because the source then delivers at whatever rate it can reach and a
    // listener hears that rate. On this host a synthetic scene at 20 MS/s
    // reaches about a fifth of realtime, and what a client sees is an audio
    // queue that keeps running dry: true about the queue and pointing at
    // the wrong component.
    //
    // Said here rather than refused, because a headless recording is a real
    // and common use of this program and it wants exactly this setting.
    // EngineInfo::realtimeFactor and sourcePacedBy are the same fact on the
    // wire, for the operator who is looking at a GUI rather than at this.
    //
    // The pace in force and not --pace, because a file whose URI says pace=
    // runs at that whatever --pace was.
    //
    // Only with a source open. SourceCapabilities defaults to Demand, so an
    // engine started with --no-source would otherwise be warned about a
    // source that does not exist, under an empty name.
    if (eng.has_source() && eng.source_capabilities().flow == source::FlowControl::Demand &&
        eng.source_pacing().paced_by == 0.0) {
        std::println(stderr,
                     "warning: '{}' is a demand source running unthrottled, so it is asked to "
                     "deliver as fast as the machine retires it rather than on a clock. "
                     "Nothing downstream paces it, so a client listening to this hears "
                     "whatever rate the source reaches, and a source that cannot reach "
                     "realtime is indistinguishable from one deliberately running flat out. "
                     "Pass --pace 1 to serve a live display; EngineInfo.realtimeFactor is "
                     "what a client reads to tell the two apart.",
                     eng.source_capabilities().uri);
    }

    // The vocoder plugins, scanned once at startup and reported by
    // Session.vocoderPlugins. Declared before the server so it is destroyed
    // after it: the set owns every loaded module, and a module's code is
    // unmapped when the set goes. Scanning cannot fail; whatever it found or
    // refused is in the set and printed below.
    const decode::VocoderPluginSet vocoders = decode::scan_vocoder_plugins({});

    // The signal decoder plugins, on the same terms.
    const decode::SignalDecoderSet signal_decoders = decode::scan_signal_decoders({});

    // The engine plugins, on the same terms and for the same reason declared
    // here: the server runs them, and their code must stay mapped until the
    // server has stopped every one.
    plugin::EnginePluginScanOptions plugin_scan;
    if (!options.plugin_dir.empty()) {
        plugin_scan.directory = std::filesystem::path(options.plugin_dir);
    }
    plugin_scan.disabled = options.no_plugins;
    const plugin::EnginePluginSet engine_plugins = plugin::scan_engine_plugins(plugin_scan);

    rpc::ServerOptions server_options;
    server_options.vocoders = &vocoders;
    server_options.signal_decoders = &signal_decoders;
    server_options.engine_plugins = &engine_plugins;

    // A plugin logs from its own thread, so one line at a time.
    static std::mutex plugin_log_lock;
    server_options.plugin_log = [](std::string_view line) {
        const std::scoped_lock held(plugin_log_lock);
        std::println("{}", line);
    };
    server_options.bind_address = options.bind;
    server_options.port = options.port;
    server_options.token.assign(token->second.begin(), token->second.end());
    server_options.detector_cpu_budget =
        options.detector_cpu.value_or(server_options.detector_cpu_budget);
    server_options.decode_lanes = options.decode_lanes;

    // Speech to text, on the engine's own GPU: the hint is the device the
    // engine chose, so whisper.cpp's Vulkan backend does not land on another
    // one this machine also exposes. Nothing is downloaded or loaded until a
    // client turns the switch on, or --transcribe does.
    {
        transcribe::WhisperOptions whisper;
        whisper.gpu_hint = eng.info().device.name;
        server_options.transcribe_prepare = transcribe::whisper_prepare(std::move(whisper));
        server_options.transcribe_model_name = std::string(transcribe::kDefaultModel.name);
        server_options.transcribe_on_start = options.transcribe;
    }

    auto server = rpc::Server::create(eng, server_options);
    if (!server) {
        // The default port is the one case where the likeliest cause is known:
        // an engine is already running beside the window. Said as a
        // possibility, because the bind can fail for other reasons and the
        // socket's own words follow.
        if (options.port == kDefaultPort) {
            return std::unexpected(with_context(
                server.error(),
                std::format("starting the RPC server on {}, revenant-ui's default port. If "
                            "another engine already holds it, --port 0 binds a free one",
                            kDefaultPort)));
        }
        return std::unexpected(with_context(server.error(), "starting the RPC server"));
    }

    std::println("");
    std::println("token file      {}", token->first);
    std::println("calibration     {}", config.calibration_path);
    std::println("vocoders        {}", vocoders.status_line());
    // The loader's sentence per file, which names the file itself.
    for (const decode::VocoderPluginReport& report : vocoders.reports()) {
        std::println("                {}", report.detail);
    }
    std::println("signal decoders {}", signal_decoders.status_line());
    for (const decode::SignalDecoderReport& report : signal_decoders.reports()) {
        std::println("                {}", report.detail);
    }
    std::println("plugins         {}", engine_plugins.status_line());
    for (const plugin::EnginePluginReport& report : engine_plugins.reports()) {
        std::println("                {}", report.detail);
    }

    // What the three knobs settled on, defaults included, so a log says what
    // a run was held to without anyone reconstructing it from the command
    // line and the library's defaults.
    if (config.probe_receivers > 0) {
        std::println("budgets         detection {:.2f} cores: detector {:.2f}, {} probes on {} "
                     "threads {:.2f}; {} decode lanes",
                     server_options.detector_cpu_budget + config.probe_cpu_budget,
                     server_options.detector_cpu_budget, config.probe_receivers,
                     config.probe_threads, config.probe_cpu_budget, server_options.decode_lanes);
    } else {
        std::println("budgets         detector {:.2f} of a core, no probes, {} decode lanes",
                     server_options.detector_cpu_budget, server_options.decode_lanes);
    }

    // One line on stderr and no second flag. Two flags that have to agree are
    // two flags that get out of sync, and the token does not make this wire
    // safe to put on a network: it is plaintext, so anything on the path can
    // read the token as it goes by and replay it.
    if (!is_loopback(options.bind)) {
        std::println(stderr,
                     "warning: bound to {}, which is not loopback. This wire is not "
                     "encrypted, so the token crosses in the clear and anything on the path "
                     "can read it and reuse it. Put a tunnel in front of this.",
                     options.bind);
    }

    // The one line a supervisor parses, and the reason for the flush. See the
    // note at the top of the file.
    std::println("listening on {}:{}", options.bind, (*server)->port());
    std::fflush(stdout);

    // Manual reset, so a handler arriving after teardown returns at once
    // rather than waiting for something that already happened.
    g_teardown_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    {
        const std::lock_guard<std::mutex> guard(g_engine_lock);
        g_engine = &eng;
    }
    if (SetConsoleCtrlHandler(console_handler, TRUE) == 0) {
        std::println(stderr, "warning: the Ctrl-C handler could not be installed, so an "
                             "interrupt will leave the device open");
    }

    std::atomic<bool> finished{false};
    const auto wall_start = std::chrono::steady_clock::now();

    // One thread for both jobs, as in revenant-cli. --duration is enforced
    // against the source's own delivered sample count rather than a wall
    // clock, because a capture replayed faster than realtime has to stop
    // after the requested amount of capture, not of an afternoon.
    std::thread monitor([&] {
        constexpr auto kPoll = std::chrono::milliseconds(10);
        auto last_line = std::chrono::steady_clock::now();
        const auto interval = std::chrono::milliseconds(options.status_ms);

        // The measured half of the warning above, said once. The config
        // warning fires on a setting and this one fires on the outcome, so
        // a source that was expected to keep up and does not gets a line
        // even when nobody thought --pace was worth passing.
        //
        // Not before five seconds of wall clock: the factor is a lifetime
        // mean and the first second of any run includes opening a device,
        // designing a prototype and filling a ring, so an early reading is
        // low on a source that is fine.
        // Said once PER SOURCE and not once per process. An operator who
        // changed radios because the first one could not keep up would
        // otherwise get no warning about the second, which is the reading they
        // changed radios to obtain. The epoch is the same counter the serve
        // loop below uses to tell a client's close from a stream that ended.
        bool behind_reported = false;
        std::uint64_t reported_for_epoch = eng.info().source_epoch;
        constexpr double kBehind = 0.9;
        constexpr double kSettleSeconds = 5.0;

        while (!finished.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(kPoll);

            const source::SourceStats stats = eng.source_stats();
            const SampleRate rate = eng.info().source_rate;
            if (const std::uint64_t epoch = eng.info().source_epoch; epoch != reported_for_epoch) {
                reported_for_epoch = epoch;
                behind_reported = false;
            }
            const double source_seconds =
                rate > 0 ? static_cast<double>(stats.samples_delivered) /
                               static_cast<double>(rate)
                         : 0.0;

            if (options.duration > 0.0 && source_seconds >= options.duration &&
                !g_stop_requested.exchange(true, std::memory_order_acq_rel)) {
                static_cast<void>(eng.stop());
            }

            const engine::SourcePacing pacing = eng.source_pacing();
            if (!behind_reported && pacing.demand && pacing.paced_by == 0.0 &&
                pacing.elapsed_seconds >= kSettleSeconds &&
                pacing.realtime_factor > 0.0 && pacing.realtime_factor < kBehind) {
                behind_reported = true;
                std::println(
                    stderr,
                    "warning: this source is delivering {:.2f}x realtime unthrottled, so it "
                    "cannot keep up and is not being held back. Audio to a listening client "
                    "arrives in fragments and the client sees that as a starving queue, which "
                    "is the wrong component. Lower the rate, or accept that this is an "
                    "offline run. EngineInfo.realtimeFactor carries the same number.",
                    pacing.realtime_factor);
                std::fflush(stderr);
            }

            const auto now = std::chrono::steady_clock::now();
            if (options.quiet || now - last_line < interval) {
                continue;
            }
            last_line = now;

            // pacing.realtime_factor rather than source_seconds over this
            // process's wall clock.
            //
            // Both counters this thread reads restart with the source, because
            // Session.closeSource made a process outlive the thing it was
            // serving: samples_delivered is per-source and so is the engine's
            // pacing window, while wall_start is once per process. Dividing one
            // by the other reported x0.38 on a dongle holding realtime
            // perfectly, the ratio climbing towards 1 as the new source's
            // seconds caught up with the old one's, which reads as a source
            // that is behind and recovering. The engine already computes the
            // honest number over the window it belongs to; this prints that.
            std::string line = std::format(
                "{:8.2f}s  x{:6.2f} | frames {} sent, {} dropped | {} vrx", source_seconds,
                pacing.realtime_factor, (*server)->frames_sent(), (*server)->frames_dropped(),
                eng.vrx_ids().size());
            if (stats.samples_lost != 0) {
                line += std::format(" | lost {}", stats.samples_lost);
            }
            std::println("{}", line);
            std::fflush(stdout);
        }
    });

    // ONE SOURCE PER run(), AND THIS PROGRAM NOW SERVES MORE THAN ONE
    //
    // run() returns when the stream ends, and since Session.closeSource landed
    // that has four causes rather than one. Two of them are this process
    // finishing and two of them are an operator using a client, so a single
    // call would exit the program the first time somebody picked a different
    // dongle in the client.
    //
    //   The source the COMMAND LINE opened ran out, or --duration was reached,
    //   or Ctrl-C. Exit, which is what every script and every test that names
    //   a source on the command line expects. Under --no-source there is no
    //   such source and this case cannot arise; see below.
    //
    //   WHAT THIS CASE USED TO SAY, until --no-source: "which is what every
    //   script and every test that drives this program expects: each of them
    //   names its source on the command line." tests/twoprocess's
    //   two_process_no_source starts this program with no source at all.
    //
    //   A source a CLIENT opened ran out, which is a recording played to its
    //   end from the picker. Keep serving, with the ended source still open,
    //   and wait for the client to close it or open another.
    //
    //   A client called closeSource. Wait for it to open another.
    //
    //   A client called closeSource and then openSource, fast enough that both
    //   happened before this loop looked. There is a source open and it is not
    //   the one that just ended.
    //
    // WHAT THE FIRST CASE USED TO SAY, before 2026-09-23: "The source ran out,
    // or --duration was reached, or Ctrl-C. Exit, which is what every script
    // and every test that drives this program expects." With a recording
    // opened from the client that exited the engine when the recording ended,
    // measured with a 60 s excerpt opened over a synthetic scene: the client
    // lost its engine, and going back to the dongle meant starting the engine
    // again, which is the restart openSource was added to remove.
    //
    // THE EPOCH IS WHAT SEPARATES THESE, and has_source on its own cannot.
    // Reading only has_source would see the last case as a source that is open
    // and running, conclude the stream ended by itself and exit, and changing
    // radios is precisely the sequence that produces it. EngineInfo::
    // source_epoch counts opens, so a number that moved means a client
    // intervened however quickly it did so, and a number past the command
    // line's means the stream that ended was a client's.
    //
    // A refused run() is not special-cased, because it does not have to be: if
    // the source went between the has_source() below and the call, the engine
    // refuses with "before a source is open" and this loop finds has_source
    // false and goes back to waiting, which is the answer either way.
    //
    // UNDER --no-source THERE IS NO COMMAND-LINE SOURCE, so the first case
    // cannot happen and every source that ends is a client's. The epoch is
    // empty rather than zero for that reason. Zero would give the same answer
    // today, because the first open makes the epoch one, but only by way of a
    // numbering detail in EngineInfo, and "no command-line source" is what is
    // actually meant. The program then waits here from the start, which is the
    // state a client's closeSource leaves it in, and ends only on Ctrl-C or
    // --duration.
    constexpr auto kSourceWaitPoll = std::chrono::milliseconds(20);
    const std::optional<std::uint64_t> command_line_epoch =
        options.no_source ? std::nullopt : std::optional(eng.info().source_epoch);
    Status ran;
    for (;;) {
        if (g_stop_requested.load(std::memory_order_acquire)) {
            break;
        }
        if (!eng.has_source()) {
            std::this_thread::sleep_for(kSourceWaitPoll);
            continue;
        }

        const std::uint64_t epoch = eng.info().source_epoch;
        ran = eng.run();

        if (g_stop_requested.load(std::memory_order_acquire)) {
            break;
        }
        if (!eng.has_source() || eng.info().source_epoch != epoch) {
            continue;
        }
        if (epoch != command_line_epoch) {
            // A client's recording ran out. Its source stays open, so a client
            // reading sourceDescriptor still finds the file it was playing and
            // sourceStats still says how far it got, until it closes it or
            // opens another; run() is not called on it again.
            while (!g_stop_requested.load(std::memory_order_acquire) && eng.has_source() &&
                   eng.info().source_epoch == epoch) {
                std::this_thread::sleep_for(kSourceWaitPoll);
            }
            continue;
        }
        break;
    }

    finished.store(true, std::memory_order_release);
    monitor.join();

    // Unregistering does not wait for a handler already inside stop(), so the
    // lock is what makes the engine safe to destroy after this returns.
    static_cast<void>(SetConsoleCtrlHandler(console_handler, FALSE));
    {
        const std::lock_guard<std::mutex> guard(g_engine_lock);
        g_engine = nullptr;
    }

    // Before the engine goes, and explicitly rather than by destructor order.
    // The server holds the engine's spectrum sink and a thread that touches
    // subscriptions; server.h requires the engine to outlive it.
    (*server)->stop();

    // After the server, whose detector hands the tracks still alive to the
    // last segment as it stops.
    eng.close_capture();

    if (g_teardown_done != nullptr) {
        static_cast<void>(SetEvent(g_teardown_done));
    }

    const double wall_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - wall_start).count();
    const source::SourceStats stats = eng.source_stats();

    // The wall clock is this process's and the sample counts are the last
    // source's, so the line says which is which rather than reading as one
    // measurement. After a closeSource and an openSource they are genuinely
    // different spans, and a run that served two radios for a minute each
    // would otherwise report two minutes' worth of one of them. Nothing keeps
    // a lifetime sample count across sources, and inventing one here to make
    // the sentence tidier would be a number no other surface reports.
    std::println("");
    std::println("served {:.2f} s of wall clock; the source open at the end delivered {} blocks, "
                 "{} samples",
                 wall_seconds, stats.blocks_delivered, stats.samples_delivered);
    std::println("spectrum   {} frames sent, {} dropped", (*server)->frames_sent(),
                 (*server)->frames_dropped());
    if (const auto written = eng.capture_stats(); written.has_value()) {
        // The last stream's writer, for the same reason the sample counts
        // above are the last source's.
        std::println("capture    {} segments, {:.1f} MiB written under {}; {} blocks dropped, "
                     "{} segments deleted, {} annotations lost",
                     written->segments_written,
                     static_cast<double>(written->bytes_written) / (1024.0 * 1024.0),
                     options.capture_root, written->blocks_dropped, written->segments_deleted,
                     written->annotations_discarded);
        if (!written->last_error.empty()) {
            std::println("CAPTURE    stopped writing: {}", written->last_error);
        }
    }
    if (stats.overrun_events != 0) {
        std::println("OVERRUN    {} events, {} samples lost", stats.overrun_events,
                     stats.samples_lost);
    }

    // A stop we asked for and got is a clean finish. Anything else is not, and
    // the difference is the exact message the graph reports when it cancels
    // itself: run() still stops the source, flushes the graph and checks the
    // scheduler after cancellation, and any of those can fail for a real
    // reason. Swallowing every error behind the latch would turn a device lost
    // to a driver reset into "stopped at the requested 30 s" and exit 0.
    const bool asked_to_stop = g_stop_requested.load(std::memory_order_acquire);
    const bool is_cancellation =
        !ran && ran.error().message.find("the engine was stopped") != std::string::npos;
    if (!ran && !(asked_to_stop && is_cancellation)) {
        return std::unexpected(with_context(ran.error(), "running the engine"));
    }
    return {};
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        print_usage();
        return 2;
    }

    auto options = parse_options(argc, argv);
    if (!options) {
        std::println(stderr, "revenant-engine: {}", options.error().message);
        std::println(stderr, "Try revenant-engine --help.");
        return 2;
    }

    if (options->help) {
        print_usage();
        return 0;
    }

    if (options->list) {
        if (auto listed = list_sources(); !listed) {
            std::println(stderr, "revenant-engine: {}", listed.error().message);
            return 1;
        }
        return 0;
    }

    // Both refused as usage, for the reason at the top of the file: either
    // one could be the mistake, and guessing would start an engine that does
    // something other than what was typed.
    if (options->no_source && !options->uri.empty()) {
        std::println(stderr,
                     "revenant-engine: --no-source and the source URI '{}' were both given. "
                     "Pass the URI to open that source at startup, or --no-source to serve "
                     "with none open and let a client choose one.",
                     options->uri);
        return 2;
    }
    if (options->uri.empty() && !options->no_source) {
        std::println(stderr,
                     "revenant-engine: no source URI. Run --list to see what is available, or "
                     "pass --no-source to serve with none open and let a client choose one.");
        return 2;
    }
    if (options->spectrum_floor_db.has_value() && options->spectrum_ceiling_db.has_value() &&
        *options->spectrum_ceiling_db <= *options->spectrum_floor_db) {
        std::println(stderr,
                     "revenant-engine: --spectrum-ceiling {:g} is not above --spectrum-floor "
                     "{:g}, so the colour map has no range.",
                     *options->spectrum_ceiling_db, *options->spectrum_floor_db);
        return 2;
    }
    if (options->spectrum_points == 0 &&
        (options->spectrum_floor_db.has_value() || options->spectrum_ceiling_db.has_value())) {
        std::println(stderr,
                     "revenant-engine: --spectrum-floor and --spectrum-ceiling set the colour "
                     "map of a spectrum stage that --no-spectrum turned off.");
        return 2;
    }

    // A budget for a thread that will not exist is refused rather than kept,
    // on the argument the colour map check above makes: an operator who set
    // it expects it to hold something, and a run that ignores it quietly is
    // the run they will read the wrong conclusion off.
    if (options->spectrum_points == 0 && options->detector_cpu.has_value()) {
        std::println(stderr,
                     "revenant-engine: --detector-cpu budgets the detector, which reads the "
                     "spectrum stage that --no-spectrum turned off.");
        return 2;
    }
    if ((options->probes == 0 || options->spectrum_points == 0) && options->probe_cpu.has_value()) {
        std::println(stderr,
                     "revenant-engine: --probe-cpu budgets the probe worker, and {} builds no "
                     "probes.",
                     options->probes == 0 ? "--probes 0" : "--no-spectrum");
        return 2;
    }

    if (auto served = serve(*options); !served) {
        std::println(stderr, "");
        std::println(stderr, "revenant-engine: {}", served.error().message);
        if (served.error().code != 0) {
            std::println(stderr, "  code {}", served.error().code);
        }
        return 1;
    }

    return 0;
}
