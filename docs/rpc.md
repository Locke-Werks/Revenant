# The wire

Revenant is two processes. One hosts the engine: `revenant-cli` drives it for
the length of one run, and `tools/engined` builds `revenant-engine`, the same
core left running with a Cap'n Proto session on the front of it. The other is
`ui/`, a separate CMake project that builds `revenant-ui` against Qt and
reaches the engine over Cap'n Proto. This file records why, what crosses, and
what does not.

The schema is `core/rpc/revenant.capnp`. The client-visible structs are
`core/rpc/types.h`. `core/rpc/client.h` and `core/rpc/server.h` are the two
ends. `core/rpc/CMakeLists.txt` splits them into two libraries and says why at
the top of the file; this file is the long version.

## Why there are two processes

Two independent reasons arrived at the same answer. Either one alone would
have been arguable. Together they closed it.

### The architecture reason

`core/engine/engine.h` opens by asserting that the engine is headless and has
no Qt anywhere, that the GUI is one client of the RPC surface, a script is
another, and a remote instance is a third. It then says the thing that matters:
that property falls out for free only if it is true from the start, which is
why the engine is built and tested with no client at all.

The root `CMakeLists.txt` backs it with two checks under
`REVENANT_ASSERT_NO_QT`, and the `headless` preset runs them in CI on every
push. One scans every header and source under `core/` for a Qt include. The
other fails if anything in the core tree called `find_package(Qt6)`. They catch
different mistakes: a developer reaching for `QString`, and a CMakeLists
quietly acquiring a dependency.

A headless engine buys remote operation, more than one client at a time, and a
core the test suite can drive without a display. None of that survives being
retrofitted, because by the time anyone notices a Qt header in `core/` it is
load-bearing.

### The build reason, measured 2026-09-19

The presets set `VCPKG_TARGET_TRIPLET` to `x64-windows-static` and
`CMAKE_MSVC_RUNTIME_LIBRARY` to `MultiThreaded`, so `revenant_core` and
everything linked against it is `/MT`. Qt 6.8.3's `msvc2022_64` kit is built
against the dynamic CRT.

Both halves were checked with `dumpbin /dependents` on this machine
(MSVC 14.44.35207) rather than assumed.

`build\ci\tools\cli\revenant-cli.exe` imports five DLLs:

```
vulkan-1.dll
ole32.dll
AVRT.dll
KERNEL32.dll
ADVAPI32.dll
```

No `MSVCP140.dll`, no `VCRUNTIME140.dll`, no `api-ms-win-crt-*`, no
`ucrtbase.dll`. That is what lets the receiver ship as one file with no
redistributable behind it.

`C:\Qt\6.8.3\msvc2022_64\bin\Qt6Core.dll` imports, among others:

```
MSVCP140.dll
MSVCP140_1.dll
VCRUNTIME140.dll
VCRUNTIME140_1.dll
api-ms-win-crt-heap-l1-1-0.dll
```

`Qt6Gui.dll`, `Qt6Qml.dll` and `Qt6Quick.dll` have the same shape.
`api-ms-win-crt-heap-l1-1-0.dll` is the load-bearing one: Qt's allocator is the
UCRT's, reached through that DLL, and the static core's allocator is its own
copy linked into the image.

The engine's API is not a C ABI. `Expected<EngineInfo>` carries a
`std::string`, `Expected<std::vector<SourceDescriptor>>` carries a `std::vector`
of four more, and `SpectrumFrame` owns a `std::vector<float>`. Calling that
in-process from a `/MD` Qt executable means the vector is allocated on the
static core's heap and freed on the UCRT's, or the reverse. The failure is not
a link error and usually not an immediate crash. It is a heap corruption that
surfaces somewhere unrelated, at a time that has nothing to do with the call
that caused it.

A process boundary is where that stops being a problem, because the two heaps
are then in two address spaces and nothing owned by one is ever freed by the
other.

## The three options

**Dynamic CRT project-wide.** Switch the presets to `x64-windows` and `/MD`
everywhere, keep one process. It is the smallest change on paper. It costs the
self-contained executable measured above: the shipped artifact becomes the exe
plus the Visual C++ redistributable as an install prerequisite, which is a
support burden on a program whose whole install story is one signed file.

It had one real point in its favour, recorded in `docs/clean-room.md`. libusb
is LGPL-2.1, the static triplet links it into the executable, and a static link
to an LGPL library carries the relinking obligation: the release has to ship
object files or an equivalent so a user can rebuild against their own libusb.
The dynamic triplet builds libusb as a DLL beside the executable, which
discharges the obligation on its own. That open item stays open under the
option that won, and `docs/clean-room.md` is where it is tracked. It is a
release-pipeline problem, not an architecture problem, and it did not buy
enough to decide this.

**Static Qt from source.** Build Qt `/MT` and link it into one executable. It
works, and it costs a multi-hour build that has to be repeated on every Qt
update, with a configure surface that breaks in ways specific to whichever
modules are enabled. Paying that on every point release, to avoid a boundary
the architecture already wanted, is the wrong trade.

**The split.** The engine stays `/MT` and self-contained, Qt stays a normal
dynamic install, and they talk over a socket. The cost is a schema, a
conversion layer, and a set of near-duplicate structs in `core/rpc/types.h`.
The duplication is bounded and visible: the schema is the contract, `types.h`
mirrors it, and `core/rpc/convert.cpp` is the only file that sees both the
schema and the engine. A field added to the schema and not to `types.h` is a
field the UI cannot see, which fails to compile in the client rather than
arriving as a silent zero.

The split also happens to be what the architecture reason wanted anyway, which
is why it won rather than merely surviving.

## The two builds

| | Main build | `ui/` |
| --- | --- | --- |
| Triplet | `x64-windows-static` | `x64-windows` |
| CRT | `/MT` (`/MTd` in Debug) | `/MD` (`/MDd` in Debug) |
| Links | `revenant_core`, `revenant_rpc_server`, `revenant_rpc_client`, capnp, Vulkan, rtlsdr, libusb | Qt 6.8.3 `msvc2022_64`, capnp |
| Builds | the engine, the tools, the tests, both RPC libraries | the Qt/QML client |
| Hosts | the `Server`, and a `Client` in-process so the suite can test the pair | a `Client` over a socket |

They are separate CMake projects, not one project with an option.
`REVENANT_BUILD_UI` exists in the root `CMakeLists.txt` and fails the configure
outright; it is not the switch for building `ui/` out of the main tree, because
the main tree's cache holds the static triplet and the wrong runtime library.
The refusal says so and points at `cmake --preset vs` from inside `ui/` and at
`docs/building.md`.

`core/rpc/CMakeLists.txt` splits the wire into two static libraries for the
same reason:

- `revenant_rpc_client` compiles the generated schema and `client.cpp`, and
  links capnp and nothing else of ours.
- `revenant_rpc_server` adds `convert.cpp` and `server.cpp`, and links
  `revenant_core`.

`ui/` does not consume `revenant_rpc_client` as a built library. It compiles
the same sources itself, against its own triplet, which is the only way to get
a `/MD` object file out of them.

**The rule that keeps this working: nothing in `core/rpc/client.cpp`,
`core/rpc/types.h` or `core/rpc/revenant.capnp` may depend on `core/engine`,
`core/dsp` or `core/source`.** `core/rpc/convert.h` and `core/rpc/convert.cpp`
are the server's alone, and they are the only files in the directory that
include an engine header. `core/error.h` is the one core header the client side
may include, because it is header-only and pulls in nothing but `<expected>`,
`<string>`, `<string_view>` and `<utility>`.

Break that rule and the client stops compiling in the Qt project. That is the
intended failure: a build error over there instead of a heap corruption.

## What crosses, and what does not

### Frequencies stay rational

`docs/conventions.md` requires integer hertz and explains at length why a
`double` frequency produces a decoder that works on one machine and fails on
another. The wire holds the same line one step further out.

A grid channel centre is `k * rate / M`, which is usually not a whole number of
hertz. Carrying it as an integer would round it, once per field, and the
resulting tuning offset in the display cannot be sourced afterwards because
nothing records where the rounding happened. So the schema has a `Rational`
struct of an `Int64` numerator and an `Int64` denominator, `types.h` mirrors it
with a `hertz()` accessor, and a display converts once, at the point where it
draws the label.

`core/rpc/convert.h` states the same invariant for the conversion layer:
nothing in it divides a rational or calls a `_hz()` helper.

### The demodulator enum is checked, not trusted

`schema::Demod` is declared ordinal for ordinal with `engine::Demod`, so the
conversion is a cast. `core/rpc/convert.h` carries a `static_assert` per mode,
every one of them, so reordering one side without the other stops the build
there. Appended modes take the next ordinal and never renumber: p25p1, dstar,
tetra, dmr, and `sam @12`, synchronous AM. WHAT THIS SENTENCE USED TO SAY: "a
`static_assert` per mode, all eight", which was five short by the time sam
arrived.
Without that, a reordered enum would retune every receiver in a saved session
to a different mode, and nothing about the symptom would point at the schema.

The inbound direction rejects an out-of-range ordinal rather than casting it,
because a Cap'n Proto enum field can legally hold a value the reader's schema
has never heard of. That is how a newer client reaches an older engine, and a
blind cast would turn it into whichever mode happens to sit at that ordinal.

### Spectrum frames cross by copy

A shared GPU texture handle for a local client is still the right answer for a
frame at the source's own rate. It is a deferred optimisation on a path that
has to exist and be correct either way, not a missing feature.

This paragraph used to say "`core/rpc/.gitkeep` planned a shared GPU texture
handle for a local client". That file was deleted with the other placeholders
in "Remove the placeholders from directories that have their contents", so the
pointer led nowhere. What the placeholder used to say was "Spectrum frames to
a local client pass by shared GPU texture handle, not by copy", which was the
plan and not the build.

The arithmetic that makes deferring it safe, from the shipped defaults in
`core/engine/engine.h`: 64 channels at a 2048-point per-channel transform,
central half kept, is 65536 bins of four bytes, so 256 KiB a frame. A display
asking for 30 frames a second therefore takes 7.5 MiB/s. `engine.h` measures
the engine's own readback at the full block rate, about 305 frames a second at
20 MS/s, at 80 MB/s. The display costs under a tenth of what the engine is
already paying to bring the frame back from the device.

Decimation happens on the engine side, which is the point of
`subscribeSpectrum`'s `everyNth`: the engine skips those frames before copying
them, so asking for fewer costs less and not more. Decimating on the client
would have paid for the copy already. A skipped frame is not a dropped one and
the counters below keep them apart.

`rpc::SpectrumFrame` owns its bins, unlike `engine::SpectrumFrame`, which hands
out a span valid only for the duration of the sink call. That is right in the
engine and wrong here: by the time a client sees a frame it has already been
copied onto the wire, and handing a UI a span into a capnp message it does not
own is a lifetime bug waiting for the first consumer that keeps a row.

Each frame carries its own `geometry`, the `[start, start + count)` source
sample range of its window, and a `sequence` counting frames the **engine**
produced, not frames this subscription received. A client that asked for
decimation knows what it asked for; what it cannot otherwise know is whether
the engine also skipped. Keeping the two distinguishable is what lets a
waterfall say it is behind instead of silently lying about the band.

**The row rate no longer follows a slow source.** A frame comes per dispatch
and a dispatch per block, so at `revenant-engine`'s 65536-sample blocks a
96 kS/s recording played at realtime drew 1.46 rows a second, which is the
"about two" the owner reported after the playtest of 2026-09-23.
`EngineConfig::spectrum_rows_per_second`, `--rows` on `revenant-engine` and 30
by default there, has `Engine::open_source` take the largest block that is a
whole number of decimations at or under `source_rate / rows` when the source's
own blocks would give fewer. The transform is unchanged, so every row is still
the full window and consecutive rows overlap by what the block shrank; a
source already fast enough keeps its block, which is every dongle rate at
65536 samples down to 1.97 MS/s, and `everyNth` is still how a client asks
for fewer. The frames in flight go up with it, to three frames' worth of the
old block's time and at most eight, so a Paced source keeps time in hand
before it loses a block. `EngineInfo::block_samples` and `frames_in_flight`
say what was settled. Measured with `revenant-loadtest` at pace 1, rows per
wall second over 30 s:

| source | block before | rows/s before | block after | rows/s after |
| --- | --- | --- | --- | --- |
| KF4FIC 7 MHz 1359UT, 24-bit WAV, 96 kS/s, 16 channels | 65536 | 1.46 | 3200 | 30.01 |
| synthetic cf32, 250 kS/s, 32 channels | 65536 | 3.79 | 8320 | 30.04 |
| synthetic cf32, 48 kS/s, 8 channels | 65536 | 0.73 | 1600 | 30.03 |

What the extra rows cost on the recording: the completion thread 1.1 ms/s
against 2.9 before, since the detector left it in the same change set; the
recording thread 3.9 ms/s against 0.3; the GPU wait 11.0 ms/s against 0.4,
which is twenty dispatches where there was one; and the detector, now fed 30
frames a second rather than 1.46, 0.8 percent of a core on the WAV's 16384
bins and 3.8 percent on the 32768-bin 250 kS/s span, well under its budget.

### A receiver's passband crosses the same way, and only when asked

`subscribePassband` is `subscribeSpectrum` per receiver: the same `everyNth`,
the same one-frame-in-flight backpressure, the same newest-wins drop, and a
capability whose release ends the subscription.

Two things differ, and both follow from it being per receiver rather than
per engine.

**It is opt in on the engine side, not just on the wire.** Until something
subscribes, that receiver records no transform and holds no device buffers
for one, and the last subscription going away frees them again. A recorder
serving eight receivers pays for none of it. That is why the method takes a
receiver id rather than there being a flag on `addVrx`: the cost is a
pipeline and a readback per frame in flight, per receiver, and it should be
borne by the pane that is looking.

**The geometry travels on the frame and not in `EngineInfo`.** Only the
transform size is engine-wide. The width of a passband's axis is the
receiver's own demodulation rate, which moves whenever its filter does, so
`PassbandGeometry` rides on every frame. Its `binZero` is the frequency the
fine stage mixed to DC, carried as an exact rational rather than derived: on
CW that is a sidetone below `VrxParams::center`, and a client that computed
the axis from the centre would draw one mode's filter a pitch out of place
and the other seven correctly.

### The detector's tracks cross, and they are polled rather than pushed

**This section did not mention the detection surface until 2026-09-20.** It
listed spectrum, passband, audio and then "nothing else", while
`Session::detections` had been on the wire since the schema was written and
`revenant-ui` had been drawing the result for as long as it has existed. The
omission is recorded rather than quietly filled, because a reader checking
whether the detector was reachable from a client found the wire document
saying it was not.

`detections(minConfidence)` answers with a `DetectionList`: the tracks above
that bar, ascending in frequency, plus the decision counters, the total held
before the bar, the threshold in force and `detectorHoldSeconds`.

**`listenForSpeech` asks the engine to listen as well.** Since 2026-12-22, and
false for a client that does not know it. While some client's calls set it, the
engine gives the signals it has named AM, NFM, USB or LSB short listening looks
on its probe receivers, and each `Detection` carries `speechConfidence` and
`speechLooks`. It lapses ten seconds after the last call that set it, so a
client that goes away stops costing probes with nothing to clean up. A
`speechConfidence` of zero with zero looks means not listened to, which is not
the same as listened to and silent. `docs/detection.md`, "Speech".

**Polled and not subscribed**, which is the opposite of everything above it.
A spectrum frame is produced whether anyone is looking or not and an old one
is still a measurement of the band at that instant. A track list is state: it
changes about ten times a second, an older one is of no use to anybody, and a
subscription would spend the wire on revisions nobody reads. So this one call
is a poll, and it is the only surface here that is.

**The first call builds the detector and answers with nothing.** No detector
runs until a client asks for one, because it costs the engine real CPU per
frame, so the first call starts it and comes back empty with `decisions` at
zero. Zero decisions is the one answer that cannot be mistaken for a quiet
band, and it exists for that reason.

**`minConfidence` is the caller's and the threshold is the engine's.** Two
clients can hold different bars and neither sees the other's, because the bar
only filters the answer. `setDetectionThreshold` changes what the detector
decides at all, so it is engine-wide and the last writer wins;
`DetectionList::detectionThresholdDb` reads back the winner rather than
echoing a request. `ui/models/engine_link.h` holds the client half of that
split and says the same thing from the other side.

A bar of exactly one is refused rather than answered emptily. The comparison
is `>=` and a track's confidence approaches one without arriving, so a bar of
one lists nothing however strong the signal is, and an empty list is what a
dead band looks like too. How near the top of that range a real signal gets
is a separate question and not a happy one: `ui/models/engine_link.h` has the
arithmetic, and the short version is that the last fraction of the range
lists an unbroken carrier and nothing else.

**Frequencies here are integer hertz and not `Rational`**, which is the one
place this document's own rule does not apply. The detector rounds once, at
measurement, out of the frame's exact rational axis. A ratio on the wire
would dress an estimate up as a grid frequency, and a client tuning to a
detection is asking to be put near a signal rather than on a channel centre.
`Detection::centerHz` is absolute and `VrxParams::center` is a baseband
offset, so tuning is `centerHz - EngineInfo::sourceCenter`.

**A talker is one detection, where tier two runs.** The detector reports a
talker on AM or FM as several spectral lines. On an engine with probe
receivers the server publishes each emitter tier two follows as one
detection over the emitter's extent, `detect::fold_emitters` in
`core/detect/tier_two.h`, and every other track as it was; `total` counts
what was published. No field was added and none changed meaning for a line
on its own, so the client needed no change. On the voice scene at 30 dB the
wire carried 5 detections at once for an AM talker and 11 for NFM at 5 kHz
deviation with no probe receivers, and 1 and 3 with four; at the last
decision each talker was one. docs/detection.md, "One detection per emitter
on the wire", has the table and what each field of the one detection is.

**A recording is detected and labelled over the wire as a radio is.** The
owner reported after the playtest of 2026-09-23 that signal identification did
nothing on a recording. The engine and this server were checked on his path,
an engine serving a paced source and a client that closes it and opens a file
with `openSource`, with `revenant-loadtest --switch-to`, polling detections
four times a second over 40 s of the KF4FIC 7 MHz excerpt from 600 s: 7
tracks and 6 labelled at one row per block, 8 and 7 at 30 rows a second. The
full 1359UT file opened at its start finds one live track in its first 35 s,
and `revenant-cli --detect` finds the same over the same seconds: 3 born, 2
dropped. A 48 kS/s cf32 opened the same way labelled 5 tracks. So the path
was not broken below the client, and "a recording opened over the wire at
realtime is detected and labelled" in `tests/rpc/test_rpc_detect.cpp` holds
it: an engine configured as `revenant-engine`, a 96 kS/s cf32 of four AM
carriers opened over the wire, and a labelled detection within its fourteen
seconds, at 30 rows a second and at one per block. What the owner saw has to
be looked for in the client, or in the recording.

### Audio crosses as raw PCM, and it queues rather than skipping

`AudioChunk`, `AudioReceiver`, `AudioSubscription` and
`Session::subscribeAudio` are in the schema as of 2026-09-20, with the codec
question answered rather than deferred: there is no codec. Raw float32 PCM, per
receiver, opt in, about 1.5 Mbit/s for a mono 48 kHz receiver, which is free on
loopback and on a LAN. Opus was refused for 20 ms of added latency and for
putting a lossy stage in the middle of a chain whose whole claim is that it is
bit exact; 16-bit PCM was refused because it adds a quantisation and a dither
decision and clips headroom a settling AGC uses.

**The engine grew a composition seam to make this possible.**
`core/engine/engine.h` now carries `AudioFanout` and `attach_audio_sink`, so a
receiver feeds a recording, a loudspeaker and any number of subscriptions at
once. The single `set_audio_sink` slot is still there underneath and is what
the fan-out installs itself into; a caller reaching it directly still displaces
everything. The server attaches once per receiver however many clients are
listening, and detaches with the last of them.

**Reaching `set_audio_sink` directly is the one way left to lose audio, and it
is a case rather than a warning.** No caller in this tree does it any more:
`tools/cli/main.cpp` was the last and moved to `attach_audio_sink` on
2026-09-20, so its recording and its monitor are two consumers of one fan-out
instead of a two-way one hand-rolled in a lambda.
`tests/rpc/test_rpc_audio.cpp` pins what happens to anyone who does reach the
slot: every other consumer goes silent, no `ended` is sent, and
`AudioSubscription.stats` goes on reporting a healthy subscription, because the
server was not asked to end anything and a sink that stops being called looks
exactly like a receiver nobody is transmitting on. A VU meter or a decoder tap
wired that way kills every wire subscriber with a green suite.

**A fan-out can outlive its receiver.** `Engine` keys them by receiver id and
nothing prunes that map on `remove_vrx`, so a receiver removed while a consumer
is still attached leaves its entry behind. A later `attach_audio_sink` on that
id is refused in the engine's own words rather than joining a fan-out no chunk
will ever reach, and the stale entry is dropped on the way out. Ids are
monotonic and never reused within one engine, so the only caller who can reach
one is a caller attaching to an id it removed itself.

**This section used to say the method was refused.** Until 2026-09-20: "the
engine holds one `AudioSink` per receiver and a second `set_audio_sink`
replaces the first, so fanning audio out to subscribers means changing
`core/engine`, and that is its own branch." That was the branch. The paragraph
before it, which said audio did not cross at all, had already been retracted
once when the codec decision landed; both retractions stay because `README.md`
and `core/rpc/revenant.capnp` carried the same claims and a reader may have
taken it from any of them.

**Backpressure is a different rule from the two display streams, not a looser
one.** A spectrum frame is a measurement of a band that is still there, so an
older one is redundant and the engine keeps the newest. An audio chunk is the
only copy of that instant. So a subscription queues, up to the depth it was
granted, and when the queue is full the OLDEST chunk goes: late audio is worse
than no audio when the point is to hear what the radio is doing now, and front
eviction is what makes `framesDroppedBefore` exact rather than approximate. A
client can check `sampleIndex == previous.sampleIndex + previous frame count +
framesDroppedBefore` on every consecutive pair; a gap larger than that was lost
upstream in the engine, which is a different fault with a different fix.

**There is no `everyNth`.** Dropping every other spectrum frame halves an
update rate and loses nothing anyone wanted. Dropping every other audio chunk
is a 50 percent duty cycle of silence. A client that wants less audio
subscribes to fewer receivers.

**The depth is clamped twice and only one clamp is in the answer.**
`bufferMillis` is clamped to 20..5000 and `bufferMillisGranted` reports it,
with zero meaning the 500 ms default and coming back as 500. A two-chunk floor
is then applied in frames when the first chunk arrives, because the server
cannot convert milliseconds to frames before it knows the receiver's audio rate
and how long a chunk is, and `EngineInfo` carries neither `block_samples` nor
the engine's default audio rate while `VrxParams::audioRate` echoes zero for a
receiver that took that default. `AudioStats::bufferFrames` is the depth
actually enforcing and is zero until the first chunk sets it. The schema's note
on `subscribeAudio` records what it used to claim instead.

The floor went untested until 2026-09-20, which is why the retraction in the
schema outlived the code that was wrong. Reaching it needs a chunk longer than
the shortest depth a client can ask for, and at the test fixture's
16384-sample blocks two chunks are 13.7 ms against a 20 ms floor, so every case
read the millisecond figure straight back out. One case now runs at
32768-sample blocks, where two chunks are 27.3 ms and the floor is what
`bufferFrames` reports.

**`AudioStats` is per subscription.** `Server::frames_dropped` is server-wide
and its own comment admits it over-counts across spectrum subscribers; a slow
client's drops must never appear on a fast client's status line, and audio has
no shared decimation to excuse it. Audio does not touch that counter at all.

**`ended` exists because audio has no visible failure.** A receiver removed out
from under a spectrum subscription freezes a picture and a frozen picture is
obvious from across the room. The same event here produces silence, and silence
is what a quiet channel with the squelch shut sounds like, so the subscriber is
told in words. It is best effort, it is never sent for a cancel the client
asked for, and a server whose event loop has already stopped cannot send it at
all; a dropped connection is the other signal.

**A client that has been sent `ended` drops the subscription capability**, and
`core/rpc/client.h`'s client did not until 2026-09-20. Keeping it had two
consequences and the visible one is the worse: `audio_stats` found the stale
capability, asked the server, and came back Ok with the dead stream's frozen
counters, so a status line polling it showed a healthy subscription on a
receiver that had been removed. The other is that the capability holds the
server's node and its queue open until the connection drops, so a client
cycling receivers accumulated one per removal. Both paths now go through the
same teardown, and the server refuses `stats` on a subscription it ended
whatever the client does.

**`squelchOpen` rides on every chunk** for the same reason: a closed gate is
not a drop and not a gap, `core/engine/graph.cpp` fills the chunk with zeros
and sends it at the full rate, and nothing else in the stream distinguishes
that from a transmitter that stopped.

**The raw tap is refused**, in the server's own words rather than the engine's,
because the engine would install a sink on it happily. `RawTapStage` hands back
interleaved complex I/Q at the coarse channel rate, which a client playing it
as two-channel PCM renders as noise at the wrong speed, at tens of times the
rate this design was costed at. An I/Q subscription is a separate method that
does not exist.

TETRA is refused too, in its own words. D-STAR and DMR are served through a
vocoder plugin since 2026-10-02, and are silence with none loaded; see "D-STAR
and DMR voice through a plugin" below. WHAT THIS PARAGRAPH USED TO SAY: "D-STAR
and TETRA are refused too, in their own words." The three digital voice
modes left the raw tap for the fine stage on 2026-09-22 and hand out complex
baseband mixed to DC at the rate their decoder was built for, 48000 S/s for
P25 and D-STAR and 72000 for TETRA, which `VrxStatus::demodRate` states. Until
that change the refusal called every one of them "a raw tap" at "the coarse
channel rate", which named the wrong path and the wrong rate for three of the
four. TETRA's refusal names the mode and the rate, says the engine has no
ACELP voice codec, and points at `subscribeDecoded`, which is what reads that
stream. WHAT THE SENTENCE BEFORE THIS ONE USED TO SAY: "It names the mode and
the rate, says the engine has no AMBE or ACELP voice codec". The AMBE half went
when D-STAR stopped being refused on 2026-10-02.

**A P25 receiver's audio is its voice**, since 2026-09-23 and on the owner's
decision that for a digital voice receiver the decoded voice takes the place
of the receiver's analog audio. The next section but one has how it is served.
WHAT THE PARAGRAPH ABOVE USED TO SAY, in its first sentence: "The three
digital voice modes are refused too, in their own words."

### What a subscription hears is levelled, and nothing a decoder reads is

Since 2026-09-23 the engine applies the receiver AGC `VrxParams` has always
declared, and applies it to what a person hears and nothing else.
`core/engine/listener_level.h` is the stage. `core/engine/graph.cpp` runs it
once per receiver per dispatch on the completion thread, after the squelch
gate, into a buffer of its own, and hands out both on every chunk:
`AudioChunk::samples` is the receiver's output as the demodulator made it and
`AudioChunk::heard` is the same frames levelled. `subscribeAudio` sends
`heard`, and so does `revenant-cli`'s loudspeaker. Every decoder lane, the RDS
route, the P25 voice route, a recording and the probe pool read `samples`.

Per mode:

- **am, usb, lsb, dsb, cw: the AGC.** A peak follower with the receiver's own
  attack and decay, holding the peak at -12 dBFS with at most 70 dB of gain.
  An envelope detector and a product detector hand out audio at the input's
  level, so without it a -60 dBFS station is -60 dBFS of audio.
- **nfm, wfm: a fixed gain of 0.25.** A discriminator's level is set by the
  deviation and not by the input, which the table below measures, so an AGC
  there would only ride the programme's loudness and pump the noise between
  transmissions. 0.25 puts full deviation, which the demodulator scales to
  +/-1, at the AGC's own -12 dBFS.
- **raw and the digital voice taps: nothing.** `heard` is `samples`.

Decoded voice is not levelled either: a `p25p1`, `dstar` or `dmr` receiver's
audio is the vocoder's PCM at whatever level the synthesis lands, which the
owner heard on 2026-10-02 as far below an `nfm` receiver's noise. The client
makes that up, not the engine. Since "Add a level control for digital voice"
the audio pane's DV control boosts every receiver of those three modes by 0 to
30 dB, in whole decibels and remembered, ahead of the mix's limiter
(`ui/audio/voice_gain.h`). It is one fixed gain rather than an AGC, because
levelling voice would ride each talker and pump between syllables.

**Off holds the gain.** `VrxParams` has no manual gain and no single fixed
gain suits a -30 and a -80 dBFS station on one band, so `agcEnabled` false
stops the AGC tracking and keeps the gain it last had; on again starts it from
the level of the next block, fading to it over 5 ms. A receiver that starts
with it off takes the gain its first block with a signal calls for. It is
tuning, not shape: `setVrxParams` changes it on a running receiver. While it
is on, an attack outside 0.1 to 1000 ms or a decay outside 1 to 60000 ms is
refused by name.

**A retune further than the receiver's passband restarts it**, priming the
envelope from the new station's first attack time, so a station 30 dB weaker
than the last is heard at the level from its first block rather than after a
decay. A nudge inside the passband keeps the envelope. A closed squelch passes
zeros and freezes the envelope, so the first syllable after the gate is not
70 dB up.

**Measured**, `tests/engine/test_engine_agc.cpp` through the engine on the RTX
4090: a cf32 file source at 1.152 MS/s rendered in the case, 16 channels (4
for wfm), 48 kS/s audio, a 1 kHz tone on each mode (AM at 80%, CW a bare
carrier pitched to 700 Hz, FM at the full deviation of the receiver's own
filter), peak over 1.0 to 1.5 s of audio.

| mode | heard, from -30 and -60 dBFS | receiver's own output |
| --- | --- | --- |
| am | -11.62, -11.62 dBFS | -31.94, -61.94 dBFS |
| usb | -11.61, -11.61 | -30.64, -60.64 |
| lsb | -11.61, -11.61 | -31.36, -61.36 |
| dsb | -11.62, -11.62 | -30.51, -60.51 |
| cw | -11.61, -11.61 | -30.00, -60.00 |
| nfm | -12.08, -12.08 | -0.04, -0.04 |
| wfm | -12.92, -12.92 | -0.87, -0.87 |

The AGC modes settle 0.43 dB above the -12.04 dBFS target on a tone, because
the attack acts only near the crests and the follower settles a little under
them; `tests/engine/test_listener_level.cpp` gets the same -11.61 dBFS from a
sine with no engine at all. wfm's 0.87 dB under full scale is the 75 us
de-emphasis at 1 kHz. Over the wire, `tests/rpc/test_rpc_agc.cpp` streams
am, usb, lsb, dsb and cw from -20 and -50 dBFS at -11.61 to -11.62 dBFS on
every stream.

DSB reads its level off a recovered carrier since "Recover the DSB carrier and
add synchronous AM". A Costas loop, `core/shaders/vrx_carrier.comp`, rotates
the receiver's baseband onto the suppressed carrier before the product
detector sees it, so a unit tone comes back at unit level whatever the carrier
phase: 0.99988 to 1.00010 over sixteen phases round the turn in
`tests/reference/test_vrx_carrier.cpp`, against 0.00006 at the worst phase
with the loop taken out. The receiver's own output in the table above was
-34.33 and -64.33 dBFS before it, which was the cosine of that tuning's phase.

WHAT THIS PARAGRAPH USED TO SAY: "DSB is the mode that can fall short. Its
product detector takes the real part of a carrier nothing recovers, so its
output is the tone times the cosine of where the receiver's oscillator sits
against the carrier, and in the wire case's first layout the weak DSB emitter
came out under -82 dBFS, which is where the 70 dB ceiling stops, and arrived at
-12.14 dBFS." `tests/rpc/test_rpc_carrier.cpp` renders that layout at -30 and
-60 dBFS and every stream arrives at -11.61 or -11.62 dBFS, the weak DSB
emitter included; with the loop disabled the same case measured -12.14 dBFS
for it again and failed.

**sam**, synchronous AM, is levelled as am is. Over the wire in the same case,
on the two AM emitters: -11.62 dBFS from both -30 and -60 dBFS, and -11.62
dBFS for a sam receiver moved 200 Hz onto the weak one, which carries its loop
across the retune, and for a dsb receiver moved 90 kHz from the strong DSB
emitter to the weak one, which restarts it.

Timing, one USB tone stepped up 20 dB and down again, heard level per
millisecond:

| constants | after the rise | after the fall |
| --- | --- | --- |
| 10 ms attack, 500 ms decay | 18.3 dB over, within 1 dB in 53 ms | 20.0 dB under, back to 14 dB under in 381 ms |
| 40 ms attack, 2000 ms decay | 19.7 dB over, within 1 dB in 207 ms | 19.9 dB under, back to 14 dB under in 1513 ms |

On a signal of constant magnitude the envelope moves 1 - 1/e of a step in
exactly the attack or the decay, to a part in a million; on a tone a rise
takes about five attack times for the reason above.

On a running receiver, switched off at 0.681 s and on at 1.676 s of audio
across a 20 dB rise at 1.0 s: -11.61 dBFS before, +8.39 dBFS held through the
rise, -11.62 dBFS once back on, with an untouched receiver on the same signal
at -11.59 dBFS through it. Retuned 20 kHz from a -30 dBFS station to a -60 dBFS
one: -11.61 dBFS before, -11.90 dBFS over 5 to 25 ms after, never above -11.62
dBFS in the first 200 ms, while the receiver's own output fell 30.17 dB.

**The decoders' input does not move.** Four receivers on one USB signal, with
the AGC at the defaults, at four times both constants, off, and at the
defaults again, hand out `samples` identical to the bit, and the switch case's
toggled receiver matches an untouched one to the bit as well.

WHAT THE CLIENT DID UNTIL THIS. The engine applied the AGC nowhere, and
`ui/audio/mix_stages.h` carried `LevelAgc`, a stopgap in the client's mix with
the same target and ceiling, because am, usb, lsb, dsb and cw arrived at
3e-7 to 2e-6 peak through `tests/rpc`'s harness and the owner heard nothing
from them. It was removed with this change: a second AGC in the mix would
re-level what the engine set and undo the hold when the AGC is off.

### RDS is served, per receiver, off the audio fan-out

**A WFM receiver below the composite rate gets a companion**, since 2026-10-02
(GitHub issue #1). Raising a stereo receiver to 171000 S/s to reach the 57 kHz
subcarrier made it mono, so `ServerImpl::open_rds` leaves the receiver alone and
opens a second one at 171000 on the same tuning, with its squelch open and the
noise blanker, notches and noise reduction off, and decodes that. The
companion follows the receiver's retunes, its epoch is the one the decoder
fences on, it is removed with the receiver's route, and `vrxIds` does not list
it. A refusal the companion meets, a filter too narrow for the composite among
them, is reported as being on behalf of the receiver the client asked about.
Everything below still describes the decoder; where it says the receiver's
audio, read the companion's for a WFM receiver below 171000.

This section used to be headed "RDS is still declared, allocated, refused" and
said that `Session::rdsStation` and `Session::setRdsRegion` remained unwired
because nothing in `core/engine` fed the decoder a composite. Both are served
as of 2026-09-20 and nothing in `core/engine` feeds the decoder still. That
part of the sentence was a prediction about which lane would do the work, and
it was wrong.

**The decoder lives in `core/rpc/server.cpp`**, one per receiver, built on the
first call to either method. It joins that receiver's audio through
`Engine::attach_audio_sink`, whose sink copies each chunk onto a decode lane
(`core/rpc/decode_lane.h`), and runs there under that route's own lock. WHAT
THIS SENTENCE USED TO SAY: "runs on the engine's completion thread inside the
sink"; "Threading" below has why it moved on 2026-09-23. That is the detector's shape, and the
detector is only half an argument for it: the detector had nowhere else it
could go, and RDS did. `core/engine` could have grown a per-receiver decode
stage. Three things decided against it. `attach_audio_sink` is the composition
point and it exists, so a second decoder seam inside the engine would mean the
one written first gets deleted, which is the argument `core/engine/vrx.h`
already made from its own side. A decoder in the engine would have to hand
state back through an `Engine` method, which means `core/engine` depending on
`core/decode` and an engine-level mirror of `decode::StationState` beside the
schema's. And nothing in the engine knows a client asked, which is the whole
saving: a receiver nobody has asked about runs no decoder.

**The composite reaches it through the ordinary audio path and costs no new
stage.** A WFM receiver whose `audioRate` is 171000 demodulates at 342000 and
decimates by two, so its audio filter's passband edge lands at 68400 Hz and the
whole composite to 59375 survives. At the usual 48 kHz the demodulation rate is
336 kHz, the passband edge is 19.2 kHz, and 57 kHz is deep in the stopband.
171000 is three times the subcarrier and 144 times the bit rate, both exact,
and it is `decode::RdsBitsConfig::rate`'s default. No new kernel, no readback
and no resampling.

**IT COSTS MORE GPU THAN A LISTENING RECEIVER, NOT LESS.** This paragraph used
to end "slightly LESS GPU than a listening receiver: the audio FIR runs at the
output rate and needs 103 taps instead of 353", and the arithmetic in that same
sentence disproves it. `core/dsp/vrx_reference.cpp` runs the audio decimation
FIR at the OUTPUT rate, one detector evaluation per tap per output sample, and
for a discriminator each of those evaluations is an `atan2`. So the count is
`output_rate * audio_taps`:

    listening   48000 x 353 = 16.9 M atan2/s
    RDS        171000 x 103 = 17.6 M atan2/s

Fewer taps, three and a half times the rate, and the product is 3.9 percent
higher. The tap counts are what the planner designs: 48 kHz of audio demodulates
at 336000 and decimates by seven, 171000 demodulates at 342000 and decimates by
two, and `kaiser_taps_for(80 dB, 0.1 * audio_rate / demod_rate)` rounded up to
odd gives 353 and 103. The error arrived with the task brief that asked for this
decoder and was repeated rather than checked. Four percent is still small, and
small is the honest claim; "less" was not.

**It is a dedicated receiver, and the rate is what makes it one** rather than
the sink. The schema used to say this call took the receiver's audio sink and
was refused on a receiver that already had one; `AudioFanout` made that false
and the retraction is in place. What is still true is that a listening receiver
at 48 kHz fails the rate condition, so the decode and the listening cannot
share one receiver unless the operator is willing to listen to a composite. It
costs one extra receiver on the grid.

**Four conditions, not the one the audio rate suggests**, each refused in its
own words naming which failed: the demodulator has to be `nfm` or `wfm`, the
audio has to be real and mono, the audio rate has to clear 148438 when the
planner designed an audio filter and `core/decode`'s own 125000 when the
decimation resolved to one, and the granted passband has to reach 59375 Hz
either side of the mix centre. A receiver that took the engine's default audio
rate is refused as well: `VrxParams::audioRate` is a verbatim echo and comes
back zero, `EngineInfo` does not carry the default, so it is a rate the server
cannot name rather than one it can check. Putting the resolved rate on
`VrxStatus` would close that and is a schema change nothing else has needed.

**Lifecycle.** Every poll asks `vrx_status` first, so a receiver removed by any
path, including one this session never saw, is answered in the engine's own
words and its decoder dropped there. `removeVrx` takes the sink off promptly.
`setVrxParams` resets the decoder, on every retune and not only one that moved
the centre: the server is handed a whole `VrxParams` and cannot tell a wider
filter from a hundred kilohertz away without keeping a copy that could go
stale, and a receiver that moved is on a different transmitter whose PS and
RadioText would otherwise be assembled over the old one's.

**The reset fences the stream and not only the struct**, which is a second
thing and was not done until 2026-09-20. `Engine::set_vrx_params` QUEUES a
control op; the recording thread applies it at the next block boundary, and
every frame already recorded is the old tuning and still on its way. Clearing
the decoder on the loop thread and stopping there handed those frames to a
decoder that had just been told it was somewhere else, so the old station's
bits became the new station's first samples. That reads as a decode rather
than as staleness, which is the worse of the two failures. `AudioChunk` now
carries a per-receiver `tuning_epoch`, the graph moves it when it applies a
retune, and the decoder discards until it crosses the boundary. Two retunes
back to back wait for two boundaries. The one case it does not fence is a
retune arriving before the decoder has seen a single chunk, where there is no
epoch to fence against and nothing accumulated to protect.

**The region defaults to `rds` and is per receiver**, where
`setDetectionThreshold` is per engine. Both are as wide as the thing they
configure: there is one detector, and there is one decoder per receiver.
Nothing infers it: no field names the region, the PI cannot decide it because
the US call sign range collides with European country codes, and getting it
wrong is silent, since PTY 26 draws as National Music in one region and Hip-Hop
in the other. A client may seed it from the tuned frequency as long as it shows
it as a setting the operator can override. Setting it on a decoder that already
exists clears everything accumulated, INCLUDING the physical layer, which the
region does not reach: every counter in `RdsHealth` is cumulative from the
moment the decoder was built, and clearing one layer would leave one struct
holding two epochs.

**Per receiver means shared by every session on that receiver**, which is the
half "per receiver" does not say and which one client can feel through
another. Two sessions polling one receiver hold one decoder between them, so
`setRdsRegion` from either clears what the other had accumulated, with no
notification and no way to tell it from a station that went off the air.

That is the same answer as `setDetectionThreshold` rather than a different
one, and the deciding argument is the same argument. A receiver is engine-wide
state: two sessions on one already share its centre, its filter and its
squelch, and either of them calling `setVrxParams` clears the other's station
too. Nobody would call that a bug, because the receiver is the shared thing
and the decoder hangs off it. A per-session decoder would mean one decode per
client per receiver on a decode lane, which is the cost the whole
"nobody asked, nothing runs" arrangement exists to keep down, and it would
make two clients disagree about a station that is one station. A client that
needs a region of its own creates a receiver of its own. It is already
creating a dedicated one to get the 171 kHz rate, so this costs nothing it was
not already paying.

**`RdsStation::fault` is how a decoder says it stopped.** Empty while it runs.
Non-empty means the receiver delivered a chunk the decoder was not built for,
an interleaved pair or a rate its loops are not sized for, and every other
field is frozen at the last chunk it accepted. Terminal for the life of the
receiver: both faults are shape, and a retune that changes the shape is
refused rather than applied, so there is nothing a client can do to that
receiver that would make it deliver a composite again. Remove it and add
another. Until 2026-09-20 a faulted decoder made `rdsStation` throw with this
sentence as the message, which threw away the state the decoder had built
before the bad chunk and put "the decoder stopped" on the same channel as "no
such receiver". The detector still refuses on its own fault and should: a
detector fault means the track list no longer describes anything, where this
one leaves a struct that was true when it was written.

**`tmc`, `ews` and `ptynCorrected` are counts and raw bits, and a client must
draw them as that.** `ews.groups` above zero is the one to surface
prominently: EN 50067 has 9A sent only in an emergency or a test of one, and
the payload is each country's own format, so show that it happened and at
most the bits in hexadecimal. `tmc` says whether a service is on air, whether
it came in through a 3A announcement, and every distinct 37-bit payload with
its reception count; show the ones with two or more receptions, which is ISO
14819-1's own confirmation rule, and count the rest. There is no event or
location code in it, because the field positions were not in the part of ISO
14819-1 that was read, and a client that picks 16 bits out and calls them a
location is inventing a layout. `ptynCorrected` marks programme type name
segments a correction touched; the decoder keeps the same mark for PS and
RadioText, and neither of those two is on the wire yet. Transparent data,
in-house and paging groups are counted in the
decoder and deliberately not on the wire: none has anything an operator reads,
and paging is somebody else's pager.

**What it costs**, measured rather than asserted: 12.07 ms of one core per
second of composite at 171000 S/s, which is 0.145 ms per chunk against the
detector's 0.201 ms per frame, per decoding receiver rather than per engine.
The CPU share is not the number that matters. It runs on the thread retiring
GPU readbacks, so what it costs is latency in front of every other sink there:
0.145 ms inside a 12 ms chunk interval. Eight decoders would be 1.2 ms of that
interval, still inside it and no longer negligible, which is where a decoder
wants its own thread instead of the sink.

All three ordinals were allocated in one pass with the login bootstrap because
a Cap'n Proto field number is permanent and three branches appending to one
schema would collide. Nothing moved when each landed, which is the whole of
what that bought.

### Every other decoder reports through one seam

`Session::decoders` lists what the engine can attach and
`Session::subscribeDecoded(vrx, decoder, receiver)` attaches one to a receiver
and streams what it recovers as `DecodedMessage`s. Sixteen decoders report
through it by the end of 2026-09-23, each one adapter and one registry row in
`core/rpc/decoders.h`, with the keys it emits listed above its adapter.
WHAT THE SENTENCE BEFORE THAT USED TO SAY: "Thirteen decoders report through
it as of 2026-09-22"; `dmr` is the fourteenth. And after that: "Fourteen
decoders report through it as of 2026-09-23"; `ais` and `dsc` are the
fifteenth and sixteenth, the same day. The registry has grown well past that
since, and the tables below are its current contents.

| Name | What comes out | What it needs from its receiver |
| --- | --- | --- |
| `p25p1` | NAC and DUID of every data unit, with the carrier offset and deviation its sync word measured; the header's talkgroup, algorithm, key and encrypted flag; each LDU1's Link Control, with its talkgroup, source or destination, emergency and encrypted flags, and each LDU2's algorithm, key and encrypted flag; on a control channel one `tsbk` message per Trunking Signaling Block, grants carrying `channel_frequency_hz` once an identifier update for their channel has been heard | Complex baseband of a `p25p1` receiver, or a `raw` tap up to 192000 S/s |
| `dstar` | The radio header's four callsigns, suffix and flags, then one message per superframe of voice frames | Complex baseband of a `dstar` receiver, or a `raw` tap up to 192000 S/s |
| `tetra` | Synchronisation bursts: MCC, MNC, colour code, timeslot, frame numbers | Complex baseband of a `tetra` receiver, or a `raw` tap up to 192000 S/s |
| `dmr` | Per timeslot: the voice LC header, embedded LC and terminator with talkgroup, source, service options and privacy; CSBKs, data and PI headers; Short LC from the CACH | Complex baseband of a `dmr` receiver, or a `raw` tap up to 192000 S/s |
| `m17` | Each link setup whose CRC checked: callsigns, type, encrypted flag; each stream's end; end of transmission | Complex baseband of a `p25p1` receiver, 48000 S/s in its 12.5 kHz channel, or a `raw` tap up to 192000 S/s |
| `rtty` | Lines of ITA2 text, 45.45 baud, 170 Hz shift, mark on 2125 Hz | Audio of a `usb` or `lsb` receiver; the sideband sets the polarity |
| `sitor_b` | Lines of text, each character from whichever of its two copies arrived | Audio of a `usb` or `lsb` receiver, tones about 1700 Hz |
| `navtex` | Each message with its B1 to B4 letters, serial and whether the preamble was clean | Audio of a `usb` or `lsb` receiver, tones about 1700 Hz |
| `psk31`, `psk63`, `qpsk31` | Lines of Varicode text, with the measured tone offset | Audio of a `usb` or `lsb` receiver, tone at 1000 Hz; QPSK31 takes its sideband from the receiver |
| `cw` | Lines of Morse text with the dots and dashes, character and overall speed, one stream per keyed tone with its `pitch_hz` and `stream` | Audio of a `cw`, `usb` or `lsb` receiver, any keyed tone from 200 to 2800 Hz |
| `ax25` | Every AX.25 frame whose FCS checked, with its APRS position, Mic-E, status or message parsed when it is APRS; a frame that arrived in an FX.25 codeblock once, flagged `fx25` with its tag and the octets corrected, and one rebuilt from an IL2P packet flagged `il2p` with its header type, the octets corrected and whether a trailing CRC matched | Audio of an `nfm` receiver |
| `pocsag` | Pages at 512, 1200 and 2400 bit/s at once: address, function, numeric or alphanumeric message | Audio of an `nfm` receiver |
| `ais` | Every AIS message whose FCS checked, with Messages 1 to 5, 11, 18, 19, 21 and 24 parsed: MMSI, position, speed and course, heading, status, name, call sign, destination, dimensions | Audio of an `nfm` receiver on 161.975 or 162.025 MHz, at least 28800 S/s |
| `dsc` | Each VHF DSC call whose error-check character agreed: format, category, both identities, telecommands, nature of distress, position and time, working channel | Audio of an `nfm` receiver on channel 70, 156.525 MHz |
| `dsc_hf` | The same calls on MF and HF, 100 baud about 1700 Hz | Audio of a `usb` or `lsb` receiver |
| `sstv` | Images by VIS code, through the image sink | Audio of a `usb`, `lsb` or `nfm` receiver |
| `wefax` | HF radiofax charts at 60, 90, 120 or 240 lines per minute, IOC 576 or 288, as grey images through the image sink, opened by the start signal and closed by the stop | Audio of a `usb` receiver |
| `ft8`, `ft4` | Each decode with SNR, DT, frequency and the message's calls, grid and report; slots timed from the wall clock | Audio of a `usb` receiver at 12000 S/s or a multiple |
| `wspr`, `jt9a`, `jt4a` to `jt4g`, `jt65a` to `jt65c` | Each decode with SNR, DT, drift, frequency and the message; WSPR adds call, grid and power, JT65 its erasure trials. 120 s slots for WSPR, 60 s for the rest, timed from the wall clock | Audio of a `usb` receiver at 12000 S/s or a multiple |
| `ale_2g` | Each 2G ALE call or sounding with its addresses | Audio of a `usb` receiver |
| `ale_3g` | Each 3G ALE PDU with its fields | Audio of a `usb` receiver |
| `mil110`, `mil110c`, `mil_39tone` | Each MIL-STD-188-110 serial tone (A/B, C) or 39-tone transmission's data bytes, rate and interleave | Audio of a `usb` receiver |
| `link11` | Each Link-11 transmission's address and data words | Audio of a `usb` receiver |
| `sitor_a` | Lines of text from an ARQ link, repetitions dropped | Audio of a `usb` or `lsb` receiver |
| `mfsk16`, `mfsk8`, `dominoex4` to `dominoex22`, `fsq` | Lines of text; DominoEX adds its secondary text | Audio of a `usb` or `lsb` receiver, tones anywhere from 300 to 2700 Hz |
| `feld_hell` | Each transmission as an image, one column a row | Audio of a `usb` or `lsb` receiver, carrier at 1000 Hz |
| `g3ruh` | AX.25 frames over 9600 baud G3RUH, APRS parsed | Audio of an `nfm` receiver at 48000 S/s or more |
| `apt` | NOAA APT images and channel telemetry | Audio of an `nfm` receiver |
| `ermes` | ERMES pages | Audio of an `nfm` receiver |
| `vdl4` | VDL Mode 4 bursts as octets | Audio of an `nfm` receiver at 57600 S/s or more |
| `dpmr` | Headers with called and own IDs, late entry, end frames | Complex baseband of a `p25p1` receiver, or a `raw` tap up to 192000 S/s |
| `drm` | FAC, SDC, text messages and data units as they change; no audio | A `raw` tap at exactly 48000 S/s |
| `vdes`, `funcube`, `cospas_sarsat` | VDES ASM bursts; FUNcube telemetry frames; 406 MHz beacon IDs and positions | A `raw` tap up to 192000 S/s; `vdes` at 38400 or more |
| `cospas_sarsat_sgb` | Second-generation 406 MHz beacon IDs, types and positions | A `raw` tap at 76800 or 153600 S/s |

Since 2026-11-02 `ais` also names Messages 14 (`safety_broadcast`) and 27
(`long_range_position`) and reports `locating_device` from the MMSI.

Wideband decoders read the source's stream through `subscribeWidebandDecoded`,
whose offset puts the signal at DC, at any tap rate from the floor below up to
the source rate:

| Name | What comes out | Floor, S/s |
| --- | --- | --- |
| `vdes_wideband` | As `vdes` | 38400 |
| `hrpt` | NOAA HRPT images, a frame message a second | 2661600 |
| `dab` | Ensemble and services, MOT objects; no audio. Exactly this rate, so the source must run at a multiple of it | 2048000 |
| `atv_fm`, `atv_am` | System M luminance frames as images | 2000000 |
| `ble37`, `ble38`, `ble39` | BLE advertising PDUs on that channel | 2000000 |
| `zwave_r1`, `zwave_r2`, `zwave_r3` | Z-Wave MPDUs at that data rate | 1000000 |
| `enocean` | EnOcean telegrams | 1000000 |
| `dect` | DECT A-field tails, RFPI and system information, repeats suppressed | 2304000 |
| `gps_l1ca`, `qzss_l1ca` | Satellite status every 5 s, subframes, clock, ephemeris, almanac, UTC; about 2 s of a core per 30 s searching | 2048000 |
| `gps_l1c` | L1C handovers from C/A, status, frames with subframe 2 clock and subframe 3 page; centred on 1575.42 MHz | 2048000 |
| `gps_l2c` | CNAV messages with type, TOW and week; centred on 1227.60 MHz | 2048000 |
| `gps_l5` | As `gps_l2c`, centred on 1176.45 MHz; about 9 dB lost to a tap narrower than the 20.46 MHz main lobe | 4092000 |
| `glonass_l1of` | Status, strings, ephemeris | 4096000 |
| `beidou_b1i` | Status, subframes, clock, ephemeris | 4000000 |
| `lrpt`, `lrpt_oqpsk` | Meteor LRPT link status every 5 s; no imagery | 288000 |
| `ahrpt` | Metop AHRPT link status and instruments every 5 s; no imagery | 6000000 |
| `gk2a_lrit`, `goes_hrit` | xRIT file names and sizes, uncompressed images; GOES adds EMWIN bulletins | 512000, 2400000 |

The `p25p1` row's Link Control and encryption sync from every LDU, and its
`tsbk` messages, are since 2026-10-02, and so are the `ax25` row's FX.25 and
IL2P frames; `core/rpc/decoders.h` lists their keys. A receiver that joins a P25
call mid-transmission now has the talkgroup at its first whole LDU1 rather than
at the next header.

WHAT THE `cw` ROW USED TO SAY it needed: "Audio of a `cw` receiver at its
default 700 Hz pitch, or a `usb` or `lsb` one with the tone at 700 Hz". Since
"Decode every keyed tone in a receiver's audio, wherever it is" the decoder
searches the audio for keyed tones and reads each as a stream; measured through
the engine, docs/sensitivity.md has the grid.

WHAT THIS PARAGRAPH USED TO SAY: that RTTY, APRS, POCSAG, PSK31, CW and M17
would each reach the wire "as one adapter and one registry row in
`core/rpc/decoders.h`, with nothing in the schema, `types.h`, the client or the
server moving". The schema, `types.h` and the client did not move. The server
did, once, for the list of modes in the right-hand column: before it, a
decoder said only whether it read complex baseband or audio, so RTTY on a `wfm`
receiver was accepted and would have printed broadcast audio as teleprinter
noise. A decoder added now is one adapter and one row again.

**`DecoderInfo::modes` names the right-hand column as a list**, since
2026-09-23, for a client that offers an operator only the decoders a receiver
can feed. It is always the whole list, never empty for "any", because empty is
what an engine older than the field sends and a client has to be able to tell
the two apart. The descriptions still say the modes in words, for a person
reading the list.

**A raw tap is held to 192000 S/s for the complex decoders.** `p25p1`, `dstar`,
`tetra` and `dmr` read their own mode's fine stage, at the rate each was written for,
or a `raw` tap, and `m17` a `p25p1` receiver or a `raw` tap. A raw tap runs at
the grid's channel rate, which nothing else caps, and a decoder's receive
filter grows with the rate and runs on a decode lane other receivers'
decoders share: at 600 kS/s P25 took 602 ms of a core per second of
input on the RTX 4090 machine, against 66 ms at 192000. WHAT THE CLAUSE
BEFORE THE FIGURES USED TO SAY: "runs on the completion thread that delivers
every receiver's output", which it did until 2026-09-23. So `subscribeDecoded`
refuses a raw tap above `kRawTapRateCap` in `core/rpc/decoders.h`, naming the
cap and the mode to use instead, and the adapter refuses the same on its first
chunk for `revenant-cli`. WHAT THIS PARAGRAPH'S PREDECESSOR USED TO SAY: "the
three complex decoders, which read any complex tap, cross as `raw`, `p25p1`,
`dstar` and `tetra`".

**One message shape and not a struct per mode.** A message carries the
receiver, the decoder's registry name, a `kind` within that decoder, a sample
span, a list of fields and an optional line of text. A field is a key and a
value that is one of an integer, a real, a flag, text or bytes, so a talkgroup
is an integer on the wire and a client sorting by it parses nothing. A struct
per mode would be a schema change, a mirror, a conversion and a client change
per decoder, and a client built before a mode existed could not show it. The
keys each decoder emits are listed above its adapter, and a key once published
is not renamed, on the ground a field ordinal is not renumbered.

**RDS stays where it is.** A station is a state that accumulates over many
groups and is polled whole; what these decoders produce is events, and an event
polled is an event missed. The two surfaces have different shapes on purpose.

**Attaching is subscribing.** Nothing decodes until something subscribes, two
subscribers to one decoder on one receiver share one instance, and the last
leaving takes it off, which is `subscribePassband`'s and `subscribeAudio`'s
rule and for their reason: a decoder costs a decode lane on every chunk.
An empty decoder name means the one named after the receiver's mode and
`decoderResolved` says which ran; the mode chooses the channel filter and the
decoder what is read out of it, so they are separate, and `ax25` reads an `nfm`
receiver's audio. On a `usb`, `lsb` or `nfm` receiver, which no decoder is
named after, an empty name is refused with the list of decoders that read it,
because a sideband receiver may be carrying any of seven. Refused in words for
a receiver that is not there, a name the engine does not have, an input the
receiver cannot give, and a receiver outside the decoder's modes: `rtty` on a
`wfm` receiver is told it needs `usb` or `lsb`, and `m17` on a `dstar` one that
it needs `p25p1` or `raw`.

**Where it runs.** On a decode lane, fed by an audio sink joined through
`attach_audio_sink` that copies each chunk onto the lane and returns, exactly
as the RDS decoder is, with the retune fence it uses: `setVrxParams` and
`setSourceCenter` reset every decoder
on the receiver and discard chunks recorded at the old tuning. The decoder is
built on the first chunk at the rate that chunk carries and never from
`VrxStatus`, because the two complex paths deliver at different rates: a
digital voice receiver's fine stage at 48000 or 72000, which `demodRate` states,
and a raw tap at the channel rate, which `demodRate` does not. WHAT THE FIRST
SENTENCE USED TO SAY: "On the engine's completion thread inside an audio sink
joined through `attach_audio_sink`". "Threading" below has the move.

**The audio decoders take the same path.** To the engine a demodulator's audio
and a complex tap are both a receiver's output through the same sink, one float
a frame or two, so an audio decoder is fed the mono audio a `usb`, `lsb`, `cw`
or `nfm` receiver produces, at the receiver's resolved audio rate, 48000 unless
it asked for another, behind the same fence and into the same 256-message
queue. The adapter refuses a chunk of any other channel count, which is what a
stereo `wfm` receiver would deliver, and the mode check above stops it getting
that far. The factory is told the receiver's mode as well as the rate, because
the sideband decides which audio tone the higher radio frequency lands on: it
sets RTTY's polarity, the polarity SITOR-B and NAVTEX try first, and the phase
direction QPSK31 reads.

**Text arrives as lines.** RTTY, SITOR-B, PSK and CW produce characters, and a
message a character would fill a subscription's 256 in 42 seconds of RTTY, so
their adapters hand out a line: at a line end, at 80 characters, or when the
channel has been quiet for ten characters, measured from when the last
character arrived rather than from where it sits, because PSK31 and CW release
their first characters in one batch once they have found the tone. Every line
carries `began_sample`, the receiver-stream index where it started, alongside
the span of the chunk that completed it. A start-stop receiver on noise frames
characters out of it, as a teleprinter does, so an RTTY line carries
`min_margin` for a client to judge it by.

**Delivery queues, as audio's does.** A message is the only copy of an event,
so each subscription holds up to 256 and evicts the oldest when full, and
`droppedBefore` on the next message says how many went. `sequence` is counted
per decoder, so two subscribers see the same numbers.

**`ended()` says why a stream stopped**, on `AudioReceiver::ended`'s argument
that a stream which simply stops looks like a quiet channel: the receiver was
removed, by anybody or by the lease ending (a receiver went with its session
before 2026-11-03); the decoder refused what the
receiver delivered, which is terminal for that decoder on that receiver; or a
`message()` call failed.

**The sample span is where the message completed**, `[startSample,
endSample)` in the receiver's own stream at `sampleRate`, which is the chunk
that delivered its last sample. It bounds when the message ended to within one
chunk and does not say where it began.

**The adapters are a header** because two programs run them and only one links
the wire. `revenant-cli --decode <name>` attaches the same code to its `--vrx`
receivers in-process and prints each message; `revenant_core` is all it links.

**Measured, not asserted**, by `tests/rpc/test_rpc_decode.cpp` on 2026-09-22
against the RTX 4090. A P25 capture carrying six headers, three in clear and
three encrypted, through a four-channel grid at 288000 S/s with the carrier 5 kHz
off the channel centre: four headers crossed with their talkgroup, algorithm,
key id and encrypted flag intact, from both of two subscribers under the same
sequence numbers. A D-STAR header crossed with every callsign and the flags.
TETRA crossed at least nine of eighteen synchronisation bursts, with MCC, MNC,
colour code and timeslot. The P25 adapter spent 83.58 ms of one core per second
of 48000 S/s input in a Debug build, and 21.50 to 24.53 ms over three runs of
the ci preset's RelWithDebInfo build. WHAT THIS SENTENCE USED TO SAY after the
Debug figure: "an optimised build was not measured".

**The audio decoders, measured** by `tests/rpc/test_rpc_decode_audio.cpp` on
2026-09-22 against the RTX 4090, on the same grid. Each transmitter from
`core/dsp/synth` is put on a carrier the way a station would: by single
sideband for the HF modes, as a keyed carrier for CW, by FM for AFSK and as
direct FSK for POCSAG, and M17 as its own 4FSK. Noise is stated in 2500 Hz at
the radio frequency and covers the silence either side of the transmission.
At 30 dB every decoder's content crossed exactly: both RTTY lines on `usb` and
on `lsb`, both SITOR-B lines, the NAVTEX message with `EA07` and a clean
preamble, all four AX.25 frames with the APRS position, status and message
parsed and the plain I frame reported as one, all four POCSAG pages including
the one at 512 bit/s, both lines of PSK31, PSK63 and QPSK31 on `lsb`, CW at
20.0 WPM, and M17's link setup, stream end and end of transmission through a
`p25p1` receiver. At a lower point near where each library test says it
degrades:

| Decoder | Point, dB in 2500 Hz | What crossed |
| --- | --- | --- |
| `rtty` on `usb` | -8 | character error rate 0.097; none at -5, 0.45 at -10 |
| `sitor_b` | -5 | character error rate 0.097 |
| `navtex` | -5 | the message exact with a clean preamble; damaged at -6, nothing at -8 |
| `psk31` | -10 | both lines exact |
| `psk63` | -7 | both lines exact |
| `qpsk31` on `lsb` | -11 | character error rate 0.10; at -12 it never acquired and printed nothing |
| `cw` | -10 | character error rate 0.059, read at 19.1 WPM |
| `ax25` | 16 | two of four frames; none at 14, all four at 20. Noise ahead of the discriminator, which has a threshold, unlike the library test's noise on the audio |
| `pocsag` | 8 | four of four pages, one with an uncorrectable codeword; all intact at 10 |
| `m17` | 15.6 | the link setup, stream end and end of transmission; 15.6 dB is `test_m17.cpp`'s 10 dB in the 9 kHz channel |
| `ais` | 22 | three of three messages, a Class A position report, its static and voyage data and a Class B report |
| `dsc` | 16 | three of three calls, a distress alert, an individual call on channel 72 and an all ships safety call |

AIS and DSC joined the table on 2026-09-23, in the same file's last two cases,
each a transmitter from `core/dsp/synth` put on the carrier as the radio sends
it: AIS as GMSK bursts, DSC as its tones phase modulated at index 2.0. At
30 dB every field the case checks crossed: the position report's MMSI,
latitude, longitude, speed and heading, the static report's name, call sign,
destination and dimensions, the Class B report's MMSI; the distress alert's
nature, position and time, the individual call's address, working channel and
acknowledgement request, and the safety call's category and channel.

Two properties of the libraries, found through the receiver and not fixed
here because `core/decode` is not this seam's to change. POCSAG at 6 and 4 dB
reports pages for addresses nobody sent, several with no uncorrectable
codeword, which is the BCH code correcting noise into an address; the page's
`corrected_bits` is how a client weighs one. M17 in the silence after a 30 dB
transmission found two link setups whose CRC failed, one BERT burst and two
packet bursts in 2.5 s, so the adapter drops all three kinds and counts the
failed link setups on the next good one.

What they cost, read off `revenant-cli` in the RelWithDebInfo build as the wall
time of a whole run with one decoder attached, not a per-decoder profile, the
sideband decoders on the 9.95 s RTTY capture and the FM ones on the 9.54 s
POCSAG capture: RTTY, SITOR-B and NAVTEX
0.031 s, AX.25 0.031 s, POCSAG 0.021 s, M17 0.041 s over its own 4.12 s,
PSK31 0.323 s, PSK63 0.353 s, CW 0.372 s and QPSK31 0.888 s. The last four mix
and filter every audio sample before decimating, and QPSK31 runs a Viterbi
decoder besides, all on a decode lane. WHAT THAT CLAUSE USED TO SAY: "all on
the completion thread", which was where the server ran them when these were
measured.

**P25 voice is on `subscribeAudio`**, since 2026-09-23. `core/decode/p25p1.h`'s
`P25Voice` turns a clear call's LDU voice frames into 8 kHz PCM; it is audio
out rather than events, so it went on `subscribeAudio` rather than this seam,
built as the smallest change this section had named: an audio route in
`core/rpc/server.cpp` for a `p25p1` receiver that runs `P25Phase1` and
`P25Voice` in the sink, under the fence the decoder routes use, with no schema
change because `AudioChunk` carries its own rate. `core/rpc/voice_audio.h`
holds it and answers the three questions:

- `sampleIndex` counts frames at 8000 S/s, `floor(start * 8000 / rate)` of the
  receiver's own chunk, so a chunk covers exactly the time the receiver chunk
  behind it covers and an upstream gap is a gap of the same length here.
- The time between calls, and an encrypted call, are silence at the full 8000
  S/s with `squelchOpen` false, which is how a closed squelch already crosses.
  `P25Voice` hands nothing out for an encrypted call, so nothing of one plays.
- The refusal became the subscription. TETRA is still refused, saying there is
  no ACELP codec in the engine. WHAT THIS USED TO SAY: "D-STAR and TETRA are
  still refused, saying there is no AMBE or ACELP codec in the engine." D-STAR
  and DMR are served through a plugin since 2026-10-02, below.

### Image decoders report on the same subscription

Added 2026-11-02 for SSTV, fax and APT, which produce a raster a line at a
time. `DecodedReceiver.image(event)` carries a `DecodedImageEvent` on the same
`subscribeDecoded` subscription as the decoder's messages. A sibling
`subscribeImages` was not added: the attach, the refusals, the retune fence and
the lifetime would all be `subscribeDecoded`'s again, and one decoder would be
two subscriptions to keep in step.

- `DecodedImageEvent` is keyed by `(vrx, decoder, imageId)`, `imageId` counting
  from 1 per decoder on a receiver, and is one of `open`, `row` or `close`.
- `open` carries `width`, `colour` (`gray8`, or `rgb888` as R G B), `lineRate`
  in nominal lines per second, `mode` (the decoder's format label, or empty),
  and `startSample` at `sampleRate` in the receiver's own stream. No height:
  an image is as tall as the transmission. No wall clock, per
  docs/conventions.md.
- `row` carries `row`, zero based, and `pixels`, exactly `width` or
  `3 * width` bytes. Rows arrive in the order produced; a decoder may resend
  an index to correct it.
- `close` carries `complete`: false when the decoder gave up, the stream ended
  or a retune reset it. Sent once, after every row.
- Images queue apart from messages, 4096 events deep, with a flight flag of
  their own, so a burst of rows never holds a message up. `droppedBefore`
  counts image events this subscription lost; a lost row is a hole the indices
  show.
- A client built before `image` existed answers it unimplemented. The engine
  then stops sending that subscription images and keeps its messages.
- An engine plugin's decoded subscription is not given images.

An adapter emits through `ChunkDecoder`'s protected `open_image`, `image_row`
and `close_image` from inside `consume`, `flush` or `reset`, and the route
drains `image_events()` after each. `register_test_decoder` in
`core/rpc/decoders.h` adds a decoder only a test binary can attach;
`tests/rpc/test_rpc_decode_image.cpp` attaches `test_raster`, a synthetic
gradient, to carry an image end to end.

### D-STAR and DMR voice through a plugin

Since 2026-10-02 `subscribeAudio` on a dstar or dmr receiver serves its voice
through a vocoder plugin, `core/rpc/plugin_voice.h`, on the same terms as P25:
mono, silent between calls, `sampleIndex` counted at the chunk's own rate.

- The plugin is the first loaded offer whose name serves the mode, by its own
  name or its codec's (`dstar` or `ambe`, `dmr` or `ambe2`), by the convention
  `core/decode/vocoder_abi.h` states beside `rv_vocoder_desc::name`, and whose
  `bit_count` is one vocoder frame: 72 bits per D-STAR voice frame, and 72 bits
  for each of the three vocoder frames of a DMR voice burst (TS 102 361-1
  clauses 4.2.2 and 6.1). The rate is the plugin's. WHAT THIS USED TO SAY: "72
  bits per D-STAR voice frame, 216 vocoder socket bits per DMR voice burst",
  with only the mode's own name routing. Corrected on 2026-10-02, when an
  AMBE+2 plugin named for its codec and taking 72 bits routed to nothing.
- With no such plugin, or one that refuses to open, the subscription is silence
  at 8000 S/s with `squelchOpen` false, and nothing says why. That is the owner's
  call: a missing plugin is not a fault in the radio.
- DMR follows one slot's call at a time, released by a terminator or a second
  without voice, and a call marked private by a PI header or the Service Options
  Privacy bit is silence and never reaches the plugin.
- `Session.vocoderPlugins` reports what the engine loaded. `revenant-engine`
  scans the `vocoders` folder beside it once at startup
  (`core/decode/vocoder_plugin.h`), holds what loaded for the life of the
  server, and prints a line per file under `vocoders` with the loader's
  reason for any refusal. The call carries the same report, each offer with
  the modes it would serve, which is empty for an offer nothing routes to;
  the client shows it as the radio panel's vocoders section. An engine older
  than the call refuses it as unimplemented, and the client says the engine
  does not report plugins rather than that there are none.
- `Session.enginePlugins`, since 2026-10-03, is the same report for engine
  plugins, the `plugins` folder, with whether each one is running.
  `docs/plugins.md` has what an engine plugin is and what it may do.

`P25Voice` hands a call over an LDU at a time, 1440 samples every 180 ms of
air, detected at the end of whichever engine block holds the LDU's last
symbol, so the voice of a call starts behind a pre-roll of the longer of 50 ms
and the longest chunk seen. A shorter one underruns by up to a chunk on every
LDU. `tests/rpc/test_rpc_voice.cpp` holds the voice to the vocoder's own PCM
for the frames the transmitter sent, sample for sample and with no gap inside
the call, at 328, 2731 and 16384 samples a chunk and over the wire through a
p25p1 receiver on a 288000 S/s capture; a fixed 50 ms underran at 16384. An
encrypted call crosses as chunks of zeros with the gate shut.

WHAT THIS PARAGRAPH USED TO SAY, headed "P25 voice is not on the wire": "and
nothing serves it", and "`subscribeAudio` refuses a `p25p1` receiver today
because its output is a complex tap", followed by the questions above.

**Two things found on the way, both in `core/decode/p25p1.cpp`.** A Header Data
Unit whose sync and NID arrived in one call and whose body arrived in the next
was reported without its header and never tried again, so through the engine a
P25 stream reported NACs and no talkgroups; that is fixed and
`tests/decode/test_p25p1.cpp` splits a header across two calls to hold it. The
other was that the decoder's output depended on how its input was blocked: the
same capture gave four of its six headers at 16384-sample engine blocks and one
at 65536, `revenant-cli`'s default. Three steps restarted at every call: the
receive filter from zeros, the discriminator against 1+0i, and each call's mean
taken as the carrier offset, costing most to least in that order. The filter and
discriminator now carry their state across calls, and each data unit is sliced
against a least-squares fit of its own sync word, so no per-call estimate
remains. The decoder's output is now identical in every blocking down to one
sample per call, and this route recovers six of six at both block sizes.
`docs/modes.md` has the measurements. D-STAR and TETRA carry their state across
calls as well since 2026-09-23, and `docs/modes.md` has theirs too: every
blocking down to one sample a call gives the whole capture's answer. WHAT THIS
SENTENCE USED TO SAY: "D-STAR and TETRA still restart their state per call and
have not been measured for it."

**The D-STAR adapter reports a transmission a superframe at a time.** `DStar`
hands a transmission over in the pieces its own structure sets, the header with
the first 21 voice frames and a piece per superframe after it, and the adapter
sends one message per piece: `header` for the first, `superframe` for each after
it, with the frame count, the running total, `ended` on the piece the clause
4.1.2 h last frame closed, and `my` and `ur` repeated so a superframe can be
placed without its header. Before 2026-09-23 it sent the header alone, with
`voice_frames` counting whatever had arrived in the same call, and dropped every
superframe after the first. A transmission still open when its receiver goes is
flushed: the server asks the decoder for what it holds, sends that and anything
still queued ahead of `ended()`, and flags the piece `flushed`. `revenant-cli
--decode` flushes every decoder when the run ends. The fifty-frame transmission
in `tests/rpc/test_rpc_decode.cpp` arrives as pieces of 21, 21 and 8.

Every other adapter that holds something is flushed the same way. POCSAG hands
over a page whose closing idle codeword the stream cut short and NAVTEX a
message still waiting for its `NNNN`, both flagged `flushed`; RTTY, SITOR-B,
the PSK modes and CW hand over the line they were gathering, CW with the
character being keyed, QPSK31 with the characters its Viterbi decoder was
still holding back and SITOR-B with the characters whose RX copy never came,
taken from the DX copy alone and counted in the line's `single_copy`, and
`ended` reads `stream_end`. A flushed message is
stamped where the last chunk ended, with no length, since no chunk completed
it. `tests/rpc/test_rpc_decode_audio.cpp` removes a receiver on each of them
with its last page, message or line still open and reads it arriving ahead of
`ended()`. P25, TETRA, AX.25 and M17 hold nothing a client could read at the
end of a stream, and a flush of one appends nothing.

### Signal decoder plugins, per receiver

A signal decoder plugin reads the source's samples around a receiver, wider
than its channel, and gives back audio, programs to choose from and text.
`core/decode/signal_decoder_abi.h` is the contract. Four calls carry it, since
2026-12-30:

- `Session.signalDecoders` reports what the engine found at startup in the
  `signal-decoders` folder beside it, a row per file, with the reason for any
  refusal and what each loaded plugin declared.
- `Session.setSignalDecoder` turns one on or off for a receiver and answers
  with its status. An empty name takes the first plugin that serves the
  receiver's mode. It is refused in words when the plugin cannot run there.
- `Session.selectSignalProgram` picks a program by an id from the status.
- `Session.signalDecoderStatus` is a poll, twice a second at the most. Nothing
  is pushed. A receiver with no decoder on answers with `on` false, and `fault`
  says why the last one ended if it ended by itself.

While a decoder has audio, `subscribeAudio` on that receiver carries it in
place of the receiver's own, and goes back when it has none. The rate and
channels of the subscription do not change, and only `audible` in the status
says which one is heard. Recordings, RDS and every other decoder go on reading
the receiver itself.

The calls are additions, methods @51 to @54. A client older than them never
notices, and hears the decoder's audio when one is on. An engine older than
them refuses each as unimplemented.

### The front end can be pointed somewhere else

`Session::setSourceCenter` retunes the source and answers with the centre the
device took, which a synthesiser with a tuning step will round.
`Session::sourceCanRetune` says whether it will work at all and over what
range, so a client can grey a control out rather than offering one that
always refuses.

The channelizer, every receiver and the whole spectrum stage work in the
source's baseband frame and are never told where the front end is pointed:
`core/engine/vrx_place.cpp` is handed the grid, the rate and the request and
nothing else. So a retune moves the device's own oscillator,
`EngineInfo::sourceCenter`, and every receiver's baseband offset, which the
engine rebases so the receiver stays on the absolute frequency it was tuned
to. A receiver whose centre then falls outside the new span is removed.

**The answer names every receiver the retune removed.** `removed` carries each
one's id, the absolute frequency it was on before the tune, why, and the
engine's sentence saying so. `cause` is `outsideSpan`, `unplaceable` when the
channel planner refused the new place, or `shapeChanged` when the new place
needs a different filter, which the graph builds for a new receiver and not a
running one; `unknown`, ordinal zero, is what a server built before the field
sends. An enum as well as `reason` because a client acts on it: an add at the
same frequency brings back a `shapeChanged` receiver and is refused for the
other two, and matching that out of the sentence would break the day the
sentence was reworded. `tests/rpc/test_rpc_session.cpp` reads both off a real
engine's refusal. By the time
it arrives the server has done for each what `removeVrx` does: every audio and
decoder subscription on it has been sent `ended()` with a reason naming both
frequencies, and its RDS decoder and ownership record are gone.
`Client::retune_source` reads the list; `Client::set_source_center` still
answers with the centre alone. Before 2026-09-23 the list was discarded in the
server: an audio subscriber on a removed receiver got no `ended()` and went
quiet, which is what a shut squelch sounds like, and `vrxIds` changing was the
only trace. `tests/rpc/test_rpc_audio.cpp` strands one of two receivers and
holds both halves.

WHAT THE TWO PARAGRAPHS BEFORE THIS USED TO SAY, and they have been false
since the rebase shipped on 2026-09-21: "a retune moves the device's own
oscillator and `EngineInfo::sourceCenter`, and nothing about a placement, a
filter, an audio stream or a subscription changes", then "A receiver stays
where it is in baseband, so it is now hearing a different piece of spectrum.
Deciding what each open receiver was *for* and moving it is the client's job".
The engine does the moving now, for the reason "Not done yet" below records.

Every other absolute frequency a client is holding is stale when the call
returns. Read `info()` again rather than adding the delta: the answer is where
the device landed, not what was asked for.

**What is deliberately not reset.** The device ring still holds samples
captured at the old centre. It is a streaming window rather than a cache,
nothing reads behind the write cursor but the channelizer's own filter
support, and the stale span is bounded by the prototype length plus one
block. Renumbering the stream to discard it would break the absolute sample
index every chunk, frame, recording and counter is correlated against, to
avoid a transient of tens of milliseconds. The spectrum's colour map is not
reset either: it tracks percentiles over about thirty seconds and recovers on
its own, where a reset would make both ends jump after every small retune.

**What is reset.** Every receiver's tuning epoch, by re-queueing each
receiver's own params so the graph advances it through the path it already
applies at a block boundary. That is what lets the per-receiver RDS fence
work for a change that is not per receiver. Above the engine, the server
drops the wideband detector, whose tracks were measured against the old
constant and describe a band that is no longer there, and clears every
decoder.

A refusal comes back in the **source's** own words. A file says a recording's
centre is a property of bytes on disk and to reopen the URI; a synthetic
scene says to move the emitters with `span_low` and `span_high`; a dongle
names the ranges it reaches. Three different things to do about it, and a
refusal composed in this layer would have replaced all three with a category.

**On an RTL-SDR the transfers stop while the tuner moves, and that is
librtlsdr's limit rather than a choice this layer made.**
`rtlsdr_set_center_freq` on a dongle that `rtlsdr_read_async` has been running
on for more than about half a second fails with `LIBUSB_ERROR_PIPE`, and
librtlsdr prints its own account of it:

```
rtlsdr_demod_write_reg failed with -9
r82xx_write: i2c wr failed=-9 reg=1a len=1
r82xx_set_freq: failed=-9
```

The first line is the transfer that failed: the DEMOD register write that opens
the RTL2832U's I2C repeater, not a tuner register. Measured on 2026-09-21 on a
Generic RTL2832U OEM with an R820T tuner, Windows 11, librtlsdr from vcpkg's
static triplet.

- One retune per process run, so no result is attributable to a previous failed
  attempt. A retune at 252 ms lands. One at 522 ms, 836 ms, 1225 ms, 2026 ms and
  5028 ms is refused.
- The URB length does not move the boundary. 16 KiB, 64 KiB and 512 KiB
  transfers all fail at around 330 ms.
- It is not this tree's code. A probe calling librtlsdr directly, `rtlsdr_open`
  then centre, rate, gain mode and agc, then `rtlsdr_reset_buffer`, then
  `rtlsdr_read_async` on a bare thread with a counting callback, then
  `rtlsdr_set_center_freq` from the calling thread, returns 0 at 310 ms and -9 at
  1026 ms and 3024 ms. So this is librtlsdr, libusb or the WinUSB binding.
- Issuing the call from inside the `read_async` callback returns
  `LIBUSB_ERROR_BUSY` instead, because a synchronous control transfer submitted
  from within libusb's own event handling cannot complete. That route is closed.

What does work, six consecutive rounds out of six: cancel the async read, join,
retune, reset the buffer, restart the async read.
`RtlSdrSource::retune_streaming_locked` is that sequence. The first
`rtlsdr_set_center_freq` after the cancel returned -9 every single time and the
second returned 0 every single time, which is why the retune is attempted up to
four times rather than once.

What it costs a client is about 330 ms of stream, roughly 790,000 samples at
2.4 MS/s. It is still a retune rather than a source change: the stream is not
ended and `EngineInfo::sourceEpoch` does not move. The gap is reported through
the path a consumer too slow to keep up already uses, `SourceStats::samplesLost`
and `overrunEvents` on the wire and `SourceBlock::dropped_before` on the block
boundary inside the engine. The sample index is advanced by the number of
samples that went missing rather than carrying on from where it stopped, which
is what keeps every timestamp after the retune right: a Paced source's timestamp
is its anchor plus its index over the rate, so an index that did not skip the
pause would put the rest of the stream a third of a second early and leave it
there.

**It is not only the retune, and that was found the hard way.** The tuner's gain
registers sit behind the same I2C repeater, so `setSourceGain` and
`setSourceGainAuto` stall exactly as `setSourceCenter` did and pay the same
pause. Only the retune stopped the transfers at first, and an operator whose
broadcast FM audio sounded overloaded reached for the dongle's own AGC from the
window and locked it up. Any control transfer to a streaming RTL-SDR goes
through the same stop now; `RtlSdrSource::with_transfers_paused` is the one
place it is written.

A receiver survives a retune, and what it hears changes. A receiver is placed in
the source's BASEBAND frame, so moving the front end drags every receiver with
it: one at an offset of +100 kHz was hearing 98.2 MHz at a centre of 98.1 and
hears 435.1 MHz at a centre of 435. Nothing refuses and nothing is dropped.
Whether that is right is an open question rather than a settled design; see "Not
done yet".

**WHAT THE TREE USED TO SAY ABOUT THIS REFUSAL, and it is now false.** The
symptom was first diagnosed as a dongle opened with no centre frequency and left
at DC. `core/source/rtlsdr_source.cpp` said of that open: **"The tuner is in a
failed state from that moment: every later rtlsdr_set_center_freq returns
LIBUSB_ERROR_PIPE, which reaches an operator as `the tuner refused 435000000 Hz:
librtlsdr returned -9` and points at the frequency they asked for rather than at
the one nobody asked for."** And `tests/engine/test_rtlsdr_source.cpp` said **"The
symptom reached the operator as `the tuner refused 435000000 Hz: librtlsdr
returned -9`, naming the frequency they asked for rather than the one nobody
asked for. Six narrower cases were written chasing it and all six passed, because
every one of them supplied a centre."**

The refusal-to-open-at-DC guard is still right and stays: asking an R820T to
lock DC does fail and does leave the tuner unable to tune. What it does not do is
explain the reported symptom, which happens on a dongle opened correctly at
98.1 MHz. Confirmed by the frequency axis in the window reading 96.75 to
99.15 MHz while every retune was still refused. The six narrower cases passed
because each of them retuned within about a quarter second of starting the
stream, not because each of them supplied a centre.

**The measurements are reproducible, and a later librtlsdr or a dongle without
this defect gets checked rather than assumed.**
`tests/engine/test_rtlsdr_source.cpp` carries four `[.probe]` cases. They are
hidden from the default run because each measures a threshold rather than
answering yes or no, and a hidden Catch2 case runs when it is named:

```powershell
$exe = "build\dev\tests\engine\revenant_engine_tests.exe"
$env:REVENANT_PROBE_DELAY_MS = "250"      # then 520, 1000, 3000
& $exe "a dongle streaming for minutes can still be tuned"
& $exe "librtlsdr on its own retunes a streaming dongle"
& $exe "librtlsdr retunes from inside its own callback"
& $exe "librtlsdr retunes a dongle whose stream is paused"
```

`REVENANT_PROBE_DELAY_MS` is milliseconds of streaming before the one retune the
first two cases issue, defaulting to 2000. Walking it across 250, 520, 1000 and
3000 is what pins the boundary, and one retune per run is what keeps a result
from being attributable to a previous failed attempt. The first case also takes
`REVENANT_PROBE_BLOCK`, in samples, which sizes the URB: 8192, 32768 and 262144
are the three transfer lengths above. Each case reports its number through
`WARN`, so it prints on a pass, and all four skip themselves with a reason when
no dongle is attached.

### Whether the source is keeping up

`EngineInfo` carries `realtimeFactor`, `sourcePacedBy` and
`realtimeWindowSeconds`.

The first is capture seconds delivered per wall second, measured over the
last two seconds, which the third states. A synthetic source asked for 20 MS/s generates about 0.20 of
realtime on the host this was written on, so everything downstream starves
and audio arrives in fragments. Before this pair existed the only
client-visible symptom was an audio queue that kept running dry, which is
true about the queue and names the wrong component: the wire is not slow, the
samples were never produced. The number itself existed, in
`revenant-engine`'s own status line as `x 0.20`, in a terminal a GUI operator
never sees.

The second is the pace in force, and the pair is the point. A factor of 0.5 is
a source that cannot keep up when the pace is zero, and is exactly what was
asked for when the pace is 0.5. A client that drew one without the other would
raise an alarm on every deliberate half-speed replay. Which pace is in force,
and how a client changes it, is the next section.

WHAT THIS PARAGRAPH USED TO SAY, before 2026-09-23: "The second is the
`--pace` the engine was started with". Nothing else could set it then.

Zero in the factor means **not measured**, which is a third state and not a
stalled source: it is what `info()` answers between opening the source and
starting the run. A source that has stopped producing reads lower from the
moment its next block is late, down to two blocks over the window, and never
as zero.

**A pause the engine made is not charged to the source.** An RTL-SDR stops
its transfers around every retune and gain change, about 330 ms each on an
R820T, and counts the samples the device produced meanwhile as lost so the
index stays on the device's clock. `Engine::set_source_center`,
`set_source_gain` and `set_source_gain_auto` add what the source lost inside
the call to the delivered count the factor is taken from, because those
samples were never late; `SourceStats::samplesLost` still counts every one.
A stall nobody asked for, a consumer too slow to drain the device for one,
pulls the factor down and leaves the window two seconds after it ends.
`core/engine/pacing_window.h` has the rule, and
`tests/engine/test_pacing_window.cpp` drives an RTL-SDR-shaped pause through
it both ways.

Measured on 2026-09-23 through the real engine on the RTX 4090, in
`tests/engine/test_engine_pacing.cpp`: a synthetic scene at 2 MS/s paced at
realtime, wrapped so that a retune throws its blocks away for 330 ms and
counts them lost the way the dongle does, polled every 50 ms. Steady, the
factor read 0.9986 to 1.0013 over three runs. Across five retunes 700 ms
apart, polls inside the pauses included, it read 0.9954 to 1.0125. The same
330 ms pause with no control call behind it pulled it to 0.838, and it was
back above 0.99 1.70 s after the pause ended.

WHAT THIS PARAGRAPH USED TO SAY, before 2026-09-23: "It is also a lifetime
mean rather than an instantaneous reading, for the reason `RdsHealth` carries
no `blockErrorRate`: a source that struggled for ten seconds and has been fine
since reads low forever." The first sentence of the section said "measured
over the whole run". Each retune took a third of a second out of that mean for
good, so after a few tunes the client called the RTL-SDR behind while its
audio was not: after N retunes in T seconds the factor was (T - 0.33 N) / T.

An engine built before the window sends `realtimeWindowSeconds` as zero, and
the client does not call a source behind on that engine's lifetime mean.

### A recording a client opens plays at realtime

Pace used to be `EngineConfig::pace`, set once by `revenant-engine --pace`, and
nothing on the wire could change it. The engine a window talks to is usually
the one started for the dongle, at the default `--pace 0`, so a recording
opened from the radio panel played as fast as the GPU retired it, measured at
319x realtime, and was heard as a burst.

**The rule.** A file source carries its own pace, `pace=` in its URI: `1` for
realtime, any positive factor, `0` or `max` for unthrottled. A file with one
runs at it whatever `--pace` says. `openSource` adds `pace=1` to a file URI
that has none, because a person listening is the reason to open a recording
from a window, so a file opened over the wire plays at realtime unless its URI
asks otherwise. The engine's own command-line source is not opened through
`openSource` and keeps `--pace`, so a headless recorder or a test run
unthrottled is unchanged; a command-line file URI with `pace=` still wins over
`--pace`. Synthetic scenes and radios are never given a default: a scene is the
host's to pace, and a radio's crystal sets its rate.

`source::with_default_file_pace` in `core/source/registry.h` is the rule,
applied in `Session.openSource`. The URI the engine then opened, with the
`pace=1` in it, is what `SourceDescriptor::uri` reports, so a session written
down from it replays at the same pace.

**Changing it.** `Session.setSourcePace` sets the open source's pace and
answers with the pace in force, which `sourcePacedBy` then reports. It applies
from the next block and the stopwatch restarts there: timed from the old
origin, a stream sped up would deliver the minutes it was suddenly behind in a
burst, and one slowed down would go silent until the clock caught up with
where it already was. It is refused with no source open, on a Paced source,
and on a source that cannot change its pace while it runs, which today is
every source but a file. Nothing else moves: not a receiver, not a
subscription, and not `sourceEpoch`.

`tests/rpc/test_rpc_pace.cpp` measures it through `realtimeFactor` on an engine
started at pace 0, once the two-second window has filled, within 3 percent: a
file opened over the wire with no `pace=` plays at 1.00x, one with `pace=4` at
4.00x, and `setSourcePace(4)` on a playing file moves it to 4.00x with the
epoch unchanged. Measured on the RTX 4090 on 2026-09-23 over two runs, a
256000 S/s recording in 4096-sample blocks: 1.0000x to 1.0008x with no
`pace=`, 4.0006x to 4.0024x with `pace=4`, and 4.0017x to 4.0031x after
`setSourcePace(4)`. `tests/engine/test_sources.cpp` has the stopwatch restart
at the source.

### The rolling capture can be browsed, and a replay of it is not recorded

`revenant-capture` lists, searches and measures a capture root from a terminal.
Three `Session` calls added on 2026-10-12 answer the same questions over the
wire, from the same code: `core/capture/catalog.h` for the list and
`core/capture/search.h` for the rest.

- `captureCatalog(fromNs, toNs)` lists every closed segment with a sample in
  the range: start, duration, centre, rate, format, bytes on disk, close
  reason and how many annotations its meta carries, plus the stream epoch and
  indices. Beside them the gaps, which are samples the writer lost inside one
  epoch (a new epoch is a restarted source and not a gap), the wall clock and
  bytes the listed segments cover, the bytes under the whole root, the data
  files still being written or orphaned, and one line per meta that would not
  read.
- `captureSearch(query)` is `run_query` over a `CaptureQuery` that mirrors
  `capture::Query` field for field. A hit carries absolute start and end in
  Unix nanoseconds, its frequency edges, confidence, SNR, family, the
  generator that wrote it, the live detector's track id, and a `replayUri`:
  `capture://` over the root from 3 s before the hit's start to 2 s after its
  end at `pace=1`, ready for `openSource` as it is. The margins are there
  because a hit is often under a second, and a replay starting on its first
  sample spends the start of the transmission on the detector's integration
  and a decoder's lock. At most 10000 hits are sent; `matched` says
  how many there were.
- `decoder` and `decoded` find a capture by who was in it. The server writes
  an annotation with generator `revenant-decode` for each identifier a
  decoder reports (talkgroup, source, MMSI, callsign and the like), one per
  sighting, extended while the same receiver keeps hearing it and closed
  after 10 s without it, on a retune or receiver removal, or when the stream
  ends. Only while the engine records. `decoder` is a decoder's name,
  case-insensitive; non-empty keeps only that decoder's annotations.
  `decoded` is a list of `DecodedTerm {key, value}`, all of which must match
  one of the annotation's identifiers, case-insensitive. Values are text, an
  integer in decimal. A hit carries the same two fields back, empty on a
  detector annotation. The span is placed by when the message reached the
  server, so its edges are good to within one decode chunk.
  `captureOccupancy`'s filter takes both as well.
- `captureOccupancy` cuts a time range into buckets and answers, for a band,
  the share of each bucket something was present in, the share a segment
  covered at all, and how many annotations touched it. A bucket with nothing
  captured is a different answer from a quiet one, which is why both shares
  cross. More than 200000 buckets is refused.

**Only the engine's own root.** Nothing here takes a path. The root is the one
`revenant-engine --capture` was given, so a session can read what this engine
recorded and nothing else on the disk, under the same login as every other
call. An engine started without `--capture` refuses all three with a sentence
naming the flag, and a client says "this engine keeps no capture" rather than
"the capture is empty". An engine that has not run a stream yet has no root
on disk, and that is answered as an empty capture.

**Off the loop thread.** The server keeps one `Catalog` for its life on a
worker of its own, started on the first call, and refreshes it before each
answer. The first call on a large root parses every meta, a few thousand for
a full ring; after that a refresh parses only what closed since. A search
also reads each meta again for the generator and track id the catalog does
not keep, cached against the meta's size, which is the catalog's own signal
that the writer or an index pass has appended to it.

**Opening a hit while the engine records.** A hit only exists in a closed
segment: the writer holds a detection until the segment it falls in closes,
and only then is it in a meta to be found. So the stretch a `replayUri` names
is on disk and finished, and the replay never reads a file the writer is
still appending to. Opening it takes a `closeSource` first, as any change of
source does, and that closes the radio's open segment with its annotations.

**A replay is not recorded.** When the source is a `capture://` replay the
engine starts no writer for the stream. Recording it into the root it reads
from would write a second copy of samples already there under a fresh epoch,
which the catalog would list as a new stream, and the ring would delete real
history to make room for the copy. So recording stops when a client switches
to a replay, the radio's last segment is closed rather than left open on a
writer nothing feeds, and `captureOn` in `SourceStats` stays true with the
counters of the last recorded stream. Recording starts again, under a new
epoch, with the next source that is not a replay.
`tests/rpc/test_rpc_capture.cpp` writes a root with a real engine, reads it
back through all three calls, opens a hit's URI on that engine, and checks the
root is unchanged after the replay ran.

**A retune a replay follows wakes the server.** The engine applies one on its
delivery thread and keeps the answer for `take_followed_retunes`, which the
server drains on its pump. Until 2026-10-12 only spectrum, audio and decoded
traffic rang the pump, so with none of it subscribed the removed receivers
were never cleaned up and no client was told. `Engine::set_retune_sink` now
rings it at the retune, the way the spectrum and audio sinks ring it for
their own traffic, and the same test file checks the list is drained with
nothing subscribed.

### A clamped passband says so in words, and an FM one is refused instead

`VrxPlacement::clampReason` is empty unless something was clamped, and is
otherwise the sentence to put in front of the operator. It names both
widths and the ratio, says what the widest receiver on that grid is, and
says the fix is the engine's channel count rather than anything the session
can change.

**WHAT THIS SECTION USED TO SAY**, before 2026-09-21: an operator clicking a
broadcast FM station on a 2.4 MS/s dongle with a 64-channel grid "asks for
200 kHz and is given about 71", and the sentence was the fix. Reporting the
clamp was not enough and could not have been. The operator hears the audio
several seconds before they read a status line, and on an FM mode a
truncated passband is not a quieter version of the station: a discriminator
recovers the instantaneous frequency of whatever reaches it, so what comes
out is the wrong audio at full strength while the waterfall shows a strong
clean carrier.

So `addVrx` and `setVrxParams` now **refuse** that placement rather than
narrowing it. The refusal is on the call that asked for it, carries the same
facts, and names the channel count that would have worked, because the grid
is sized in `Engine::open_source` and cannot be changed while the source is
running: it fixes the prototype filter, the twiddle table, the whole graph,
the ring's floor capacity and `EngineInfo::spectrum`, whose geometry every
spectrum subscriber read once.

The refusal is narrow on purpose, two conditions together. The mode has to
be one where a clamp changes what the demodulator produces rather than how
much of it, which is NFM and WFM and nothing else. And the grant has to
have fallen below the mode's own entry in `dsp::default_passband`: a WFM
receiver asking for 300 kHz and granted 250 still has the whole broadcast
channel. Everything else clamps and reports exactly as before, because an
envelope or product detector given a narrower filter is exactly a receiver
with a narrower filter, and refusing those would train an operator to
ignore the refusal on the mode where it matters.

`clampReason` is prose and is never parsed. `bandwidthClamped` and the
granted pair are the machine-readable half and are not going anywhere.

### Where a mode comes from

**WHAT THIS SECTION USED TO SAY**: "Nothing infers a mode from a bandwidth.
Occupied bandwidth does not determine modulation, and a click-to-tune
surface that guessed would be a different wrong answer." That was true about
modulation and wrong about what it implied, which was that the honest move
was to infer nothing. Inferring nothing is not neutral: `VrxParams::demod`
defaults to `nfm`, so a client that chose nothing chose NFM, and NFM with a
16 kHz filter on a 145 kHz broadcast station is the guess that cost the
evening.

`engine::demod_for_signal` is the rule now. It takes the occupied bandwidth
the detector measured and, when a `characterise::ModulationFamily` is known,
that too; `core/engine/vrx_place.cpp` carries the derivation and the list of
what the rule gets wrong, which is long and starts with AM. The engine
characterises detections on probe receivers of its own (`core/engine/probe.h`)
and identifies protocols by their verified sync (`core/identify/identify.h`),
and since 2026-09-23 `Detection.label` carries the answer: a modulation, a
digital family, a protocol or nothing, with whether a client may set a receiver
from it. A client with a label sets the mode from it; one without uses the
width. `revenant-engine --probes` sizes the pool and `--probes 0` sends every
detection unlabelled.

WHAT THIS PARAGRAPH USED TO SAY after "starts with AM": "Nothing on the wire
carries a family, so a client working from `Detection` alone uses the width.
The engine does characterise detections now, on probe receivers of its own
(`core/engine/probe.h`), and the answer stays on the detector's track:
`docs/detection.md` settled that nothing goes on the wire as a family."

WHAT THE SECOND SENTENCE USED TO SAY: "Nothing on the wire carries a family
yet, because `core/characterise` reads complex baseband and is not wired into
the engine". `ui/models/receiver_match.h` is the Qt
client's copy of the width half, on the same terms as `kDemodNames`: the
client links no part of the engine.

### Nothing else crosses

No complex baseband, no GPU handles, no device memory. `core/engine/engine.h`
promises that samples cross the bus once, into the device ring, and that
nothing returns to host memory except audio PCM, decoded symbols and detection
metadata. The wire is downstream of that promise and does not widen it.

What the schema does carry is the state a client needs to draw and control:
`EngineInfo` with the device, grid, rates and spectrum geometry;
`SourceDescriptor` for a picker; `SourceStats` and `VrxStatus` for the
counters; the `DetectionList` above, which is the detection metadata the
engine's promise names and the reason that clause is in it; and `RdsStation`
and `DecodedMessage`, which are the "decoded symbols" clause of the same
promise now that something decodes. Nothing new crosses the bus for either:
the composite is audio PCM the engine already returns, a digital voice
receiver's baseband comes back through the same readback at its decoder's
rate, and the decode happens on the host. A `Transcript` is text made from
that same returned audio, by a recogniser that does run on the device; "Speech
to text" below has what that costs.
Overruns and lost samples travel because they are correctness events, and a
remote client is exactly the caller that cannot read the log.
`VrxStatus::audioDropped` travels beside them and is narrower than it reads:
it is frames the engine handed to a receiver's sink and had refused, which
also ends the run, so it is normally zero. It used to be incremented by the
squelch mute, which is not a dropout at all. What a listener missed belongs to
a consumer rather than to a receiver, and `AudioStats::framesDropped` is where
a subscription's own losses are counted.

`EngineInfo` also carries `ringClamped` and `ringClampReason`. They are how a
remote client learns the engine did not build what it was asked for, and they
are not ring trivia. `core/engine/engine.cpp` overloads
`RingGeometry::clamp_reason` as the only field in `EngineInfo` that can hold a
sentence, so a clamped channel count or block size rides out in it alongside a
clamped ring, appended after the ring's own reason when there is one. That
file's comment names the failure it prevents: a caller who asked for 4096
channels, got 2048, and finds out when a frequency lands in the wrong channel.
Leaving the pair off the wire handed a remote client that failure exactly.

The schema, `core/rpc/types.h`, `core/rpc/convert.cpp` and
`core/rpc/client.cpp` all carry them, so a UI holding an `rpc::EngineInfo`
sees what the engine said.

**This paragraph used to end by saying `read_engine_info` did not read the
pair back, so `ring_clamped` arrived false whatever the engine had set.** It
was written in the same round that made it untrue, and the correction is
recorded rather than swapped out, because a field the schema carries and the
client silently drops is exactly the shape of gap a reader assumes is still
open. `read_engine_info` reads `getRingClamped()` and `getRingClampReason()`
into the struct. `tests/rpc/test_rpc_session.cpp` compares the reason against
the engine's own string byte for byte and checks that it names both the
transform that was asked for and the smaller one that was built, with a
control arm on an engine that clamps nothing so two empty strings cannot pass
for a match.

## Threading

Seven kinds of thread on the server side, and none of them is the same
thread: the caller's, the event loop, the engine's completion thread, the
listing worker, since 2026-09-23 the sigid lane and the decode lanes, and since
2026-10-03 the transcriber's worker. "Who runs what, measured" below has the
sigid lane and the decode lanes and why they exist; "Speech to text" below has
the transcriber.

WHAT THIS SECTION'S FIRST SENTENCE USED TO SAY: "Four threads on the server
side, and none of them is the same thread." And then, from 2026-09-23: "Six
kinds of thread on the server side, and none of them is the same thread". The
transcriber's worker is the seventh.

The caller's thread constructs the `Server` and later stops it. The Cap'n Proto
event loop, which the `Server` owns, is the only thread that may touch a
capability. That is not a performance guideline: kj's promise machinery is not
thread safe, and calling a capability from elsewhere corrupts it. The engine's
completion thread is where the `SpectrumSink` fires, which makes it the one
thread that must never touch a capability at all.

**This section used to say there were three, and the correction is recorded
rather than quietly renumbered**, because for as long as there were three that
was the whole of the threading story, and a reader who learned it here would
have no reason to go looking for a fourth. The fourth is the listing worker.
`Session::listSources` calls `source::describe_sources()`, which
`core/source/registry.h` documents as costing more than enumeration because
some backends must briefly open a device to answer; for the RTL-SDR backend
that is `rtlsdr_open`, a libusb open, claim and reset. Run on the loop thread
it dispatched nothing for the whole of that, so one dongle's enumeration held
up every other client's calls, the spectrum fan-out, and the shutdown
fulfiller `stop()` waits on. `core/rpc/server.cpp` starts the worker lazily on
the first `listSources` and returns the result through the same cross-thread
fulfiller the sink uses. One worker and one queue, so listings stay serialised
the way the loop thread serialised them, and two clients asking at once do not
open the same dongle twice. `stop()` closes the queue and joins the worker
before it ends the loop: a listing's result arms the loop, so the thread that
can fire one has to be joined while the loop is still there to be armed.
`core/rpc/server.h` states the same inventory.

The bridge between the engine's completion thread and the loop thread is a
cross-thread promise fulfiller. The sink copies the frame into a single-frame
slot, fulfils a promise the loop thread is already waiting on, and returns.
The loop thread wakes, drains the slot and does the capability work. A mutex around the capability would not help, because
the problem is the promise system's ownership model rather than a data race on
one field.

**This section used to prescribe `kj::Executor::executeAsync`, and that was
wrong.** The correction is recorded rather than quietly swapped, because
`executeAsync` is the answer an experienced kj reader would expect to be right.
`kj::Executor::send` sets `event.replyExecutor = getCurrentThreadExecutor()` for
every asynchronous request, and `getCurrentThreadExecutor()` requires a kj event
loop on the calling thread. The engine's completion thread runs none, so the
call throws instead of delivering anything. Dropping the result is not a way
round it: kj's own header says the promise `executeAsync` hands back belongs to
the requesting thread, and that destroying it blocks until the executor thread
acknowledges cancellation, so there is no fire-and-forget form of the call even
from a thread that does have a loop.

`executeSync` does work from a thread with no loop, and is still wrong here for
a reason specific to this service. It blocks its caller until the loop thread
reaches the work, and the caller here is the thread retiring GPU readbacks.
The loop thread owes that thread nothing in return: it is serving every other
client on the socket, so whatever the slowest of them asked for is what the
completion thread would be parked behind.

This paragraph used to offer a device enumeration as the example of what the
loop might be busy with. That is the one call which has since been moved off
the loop thread, so the example now argues against itself, and
`core/rpc/server.h` has dropped it too. The objection never rested on it:
blocking the completion thread on the loop thread is wrong whatever the loop
is doing.

`kj::newPromiseAndCrossThreadFulfiller` is the primitive kj documents as safe to
fire from any thread, and it does not block the thread that fires it. The
executor is still captured at startup and held with `addRef`, because the
cross-thread promise keeps a bare reference to the executor of the thread that
created it and kj destroys an unreferenced `Executor` along with its loop.
`core/rpc/server.h` states the same contract and `core/rpc/server.cpp` opens by
proving it.

On the client side a `Client` owns a thread running its own event loop. Every
method is synchronous from the caller's point of view: it hands work to that
loop and waits. Calls are serialised, so two threads may call one `Client`
without tearing, though they will queue.

The frame callback is the exception, and the one thing a UI has to get right.
It is invoked **on the event loop thread**. It must not call back into the same
`Client`, and it must return quickly, because everything else that connection
is doing is waiting behind it. A UI copies the frame and posts a wake-up to
its own thread, not the frame. `ui/models/engine_link.h` does that with a
queued metacall carrying no payload, and deliberately not with a queued signal
carrying the frame: a frame is 256 KiB, so a queued signal would copy the bins
into Qt's event queue and grow it without bound the moment the GUI thread
stalled, which is the failure the wire already decided against one layer down.
Three buffers cycle instead, a latch keeps one wake-up in flight at a time,
and the newest frame replaces the one waiting.

**"A UI copies the frame and posts it to its own thread" is how that sentence
used to read**, and the correction is recorded because the old version is
almost right. What crosses is the wake-up; the frame stays in a buffer the
link owns. A consumer following the earlier wording literally rebuilds the
unbounded queue one layer above where the wire refused it.
`core/rpc/client.h` has been corrected the same way and points at
`ui/models/engine_link.h` as the worked example.

One subscription per `Client`. Subscribing again replaces the first. Two
waterfalls in one process is a reason to want two rates, not two connections,
and allowing two would put the drop policy somewhere it cannot be reasoned
about.

### Who runs what, measured

After the playtest of 2026-09-23 the owner reported that decoding P25 off the
dongle while signal identification had many tracks going made the engine chug
and IMBE decoding troublesome, and asked for decoding, the display and signal
identification to be disconnected so they cannot contend. The order of
precedence he gave: the receivers being listened to first, the display next,
signal identification with what is left.

**How it was measured.** `tools/loadtest`, `revenant-loadtest`, runs an engine
configured as `revenant-engine` configures itself, this server on an ephemeral
port, and a client doing what `revenant-ui` does: the spectrum at every frame,
detections polled four times a second, a `p25p1` receiver with its voice on
`subscribeAudio`, its `p25p1` decoder on `subscribeDecoded` and its passband
subscribed. It reports P25 LDUs verified (nine IMBE frames each), the voice
stream against a playout at 8000 S/s held to wall time with a 50 ms lead,
display rows per second, the detector's and the probes' work, CPU per named
thread, and `Engine::load` and `Server::load` deltas. Scenes, at 2.16 MS/s:
the labelled scene from `siggen labelled` (twelve emitters, P25 at -150 kHz),
light; and the same summed with 300 random emitters from `siggen wideband` at
the same noise floor, heavy, with four `nfm` receivers on audio and sixteen
probes. Both played with `pace=1&flow=paced`, which makes the file lose a
block the engine cannot take, as the dongle does. "Busy" is `--cpus 4 --burn
4`: the process confined to four logical processors with four threads of
arithmetic at normal priority beside it, standing in for a build or a test run
on the same machine. A 30 s window after 8 s of warm-up, on the Ryzen 9 7950X
and RTX 4090, with the owner's own engine running on the dongle beside it at
about 38 percent of one core. Offered, from an unthrottled run with nothing
else attached: 5.30 LDU/s on the light scene and 5.29 on the heavy.

    revenant-loadtest "file:///<scene>.cf32?rate=2160000&format=cf32&center=450000000&pace=1&flow=paced" \
      --p25 -150000 --passband --probes 16 --nfm -600000,-800000,550000,850000 \
      --cpus 4 --burn 4 --warmup 8 --seconds 30

**Before**, at fc9140a with the counters added:

| | light | light, busy | heavy | heavy, busy (three runs) | heavy, busy, no sigID |
| --- | --- | --- | --- | --- | --- |
| LDU/s | 5.28 | 5.27 | 5.28 | 5.30, 5.25, 5.19 | 5.28 |
| samples lost | 0 | 0 | 0 | 0, 262144, 393216 | 0 |
| voice underruns | 0 | 0 | 0 | 4, 6, 4 | 0 |
| voice starved, ms | 0 | 0 | 0 | 82, 144, 203 | 0 |
| voice arrival jitter p99, ms | 4.5 | 31.3 | 17.9 | 82, 176, 235 | 31.5 |
| completion thread busy, ms/s | 28.7 | 42.7 | 32.6 | 46.5, 46.1, 45.4 | 27.5 |
| completion handler longest, ms | 6.8 | 43.6 | 6.7 | 14.8, 14.7, 14.8 | 14.7 |
| probe worker CPU, % of a core | 6.7 | 11.6 | 57.3 | 52.2, 54.3, 58.8 | none |
| probes characterised | 18 | 17 | 127 | 77, 80, 99 | none |
| labelled tracks | 14 | 14 | 98 | 70, 75, 75 | none |

**What contended was plain CPU, not a lock and not the GPU.** On the busy
heavy runs the completion thread spent 26 ms/s in audio sinks, which were the
two P25 decoders and the voice stream, and 17 ms/s in the spectrum sink, which
was the detector, all serially on the one thread that retires every frame; the
probe worker, at normal priority, took 52 to 59 percent of a core; and four
other normal-priority threads wanted the same four processors. When the
completion thread fell three frames behind, 91 ms at 65536 samples a block,
the recording thread found no free frame slot and the paced source lost the
block: four and six of them in two of the three runs. The same load with no
detections polled, so no detector and no probes, lost nothing, and with the
detector running but no probe receivers it lost nothing either. The
detections poll was not waiting on the detector's lock for long, 2.2 ms in
total over 114 polls at the worst, and the GPU wait was the same 13 to 31 ms/s
in runs that lost blocks and runs that did not. The LDU count hardly moved,
because six lost blocks are 182 ms of air, about one LDU; what an operator
hears is the voice stream running dry, four to six times in 30 s for 82 to
203 ms.

**What changed.**

- Every thread has a class, `core/thread_role.h`. Listening, above normal: the
  source's delivery threads, the pool workers that copy its blocks, the
  completion thread and the decode lanes. Display, normal: this loop. Signal
  identification, below normal: the sigid lane and the probe pool's finishing
  threads.
- The decoders, the P25 voice stream and RDS run on two decode lanes,
  `core/rpc/decode_lane.h`, fed by sinks that copy the chunk and return. A
  receiver's own audio, a copy into a queue, stays on the completion thread.
- The detector and tier two run on the sigid lane in `core/rpc/server.cpp`,
  fed by a spectrum sink that copies the frame into one of four slots and sheds
  it when none is free. A poll and `sourceStats` read a copy the lane publishes
  after each decision, so the loop never waits on the detector's lock.
- Signal identification holds two cores between its threads, the owner's
  decision of 2026-11-03 ("I'd be fine with 2 cores maxed all the time for
  detection"), each charged in its own CPU time, `core/engine/cpu_budget.h`:
  a quarter of a core for the detector, `ServerOptions::detector_cpu_budget`,
  and 1.75 cores for the probe pool's two finishing threads,
  `EngineConfig::probe_cpu_budget` and `probe_threads`. Past it the detector
  sheds frames and the probes start later. Below-normal priority is what
  keeps them off the source, completion and decode threads; the budget is
  what bounds the total. WHAT THIS USED TO SAY: "half a core for the probes",
  on one thread. That half core was sized when probes were the only thing
  bounding the worker, and the measurements below were taken under it; they
  stand as the record of that configuration. docs/detection.md, "Which
  detection tier two looks at first", has the measurement of this one. On an unthrottled Demand source neither sheds; the
  completion thread waits instead, which is the graph's own rule for a source
  with no clock.
- `revenant-engine` sets all three: `--detector-cpu` takes a share of one core
  above 0 and at most 1, because it holds one thread, `--probe-cpu` cores
  above 0 and at most 2, the pool's two finishing threads, and `--decode-lanes` takes 1 to 16 lanes, 16 being the 7950X's
  physical cores and every lane running above normal priority. Zero is refused
  for a budget rather than read as off, since a bucket that never refills
  starts nothing; `--probes 0` is how to run without probes. A budget for a
  thread the run will not build, `--detector-cpu` with `--no-spectrum` or
  `--probe-cpu` with `--probes 0`, is refused too. The startup block prints a
  `budgets` line with what was settled, defaults included, and
  `tests/rpc/CMakeLists.txt` runs each refusal.

**After**, the same runs:

| | light | light, busy | heavy | heavy, busy (three runs) | heavy, busy, no sigID |
| --- | --- | --- | --- | --- | --- |
| LDU/s | 5.29 | 5.28 | 5.28 | 5.30, 5.31, 5.31 | 5.30 |
| samples lost | 0 | 0 | 0 | 0, 0, 0 | 0 |
| voice underruns | 0 | 0 | 1 | 0, 0, 0 | 0 |
| voice starved, ms | 0 | 0 | 4.1 | 0, 0, 0 | 0 |
| voice arrival jitter p99, ms | 4.6 | 2.7 | 17.4 | 2.6, 2.9, 2.6 | 2.5 |
| completion thread busy, ms/s | 1.6 | 1.0 | 3.8 | 1.7, 1.8, 1.7 | 1.0 |
| completion handler longest, ms | 0.20 | 0.10 | 0.73 | 0.12, 0.11, 0.09 | 0.08 |
| probe worker CPU, % of a core | 6.6 | 0.8 | 48.3 | 0.6, 0.7, 0.5 | none |
| probes characterised | 18 | 0 | 111 | 0, 0, 0 | none |
| labelled tracks | 14 | 0 | 90 | 0, 0, 0 | none |

The decode lanes took 26.5 ms/s between them on the busy heavy runs, the time
the completion thread used to spend in audio sinks, with a chunk queued 0.005
ms on average and 0.09 ms at the longest. The sigid lane consumed every frame,
992 to 994 of them, at 1.1 to 2.2 percent of a core, and shed none. The one
underrun, on the heavy run with the machine idle, was 4.1 ms long, and that
run's arrival jitter, p99 17.4 ms, is the 17.9 ms the same run had before.

**What it costs signal identification**, stated because it is the owner's
order working rather than a side effect. With every processor busy, the probe
worker gets almost nothing: no probe finished in any of the busy windows, so
no track was labelled, where before the probes took half a core and labelled
70 to 75. With the machine idle the half-core budget bounds the heaviest
scene at 111 probes and 90 labels in 30 s against 127 and 98 with no budget.
The detector itself kept up everywhere.

## Speech to text

Added on 2026-10-03. The engine turns what its receivers hear into text and
serves it as transcripts, each pinned to the source samples and the passband
it was heard on. The schema's "SPEECH TO TEXT" block in
`core/rpc/revenant.capnp` is the contract, `core/transcribe/` holds the
pieces, and `core/transcribe/utterance.h` names them in the order audio
passes through them.

### What the owner decided

On 2026-10-03, and encoded rather than re-decided anywhere below:

- **One global switch.** While it is on the engine transcribes every receiver
  that makes speech. It is independent of the rack's "auto DV" and "auto
  voice" switches, which only open receivers. Auto voice listens for speech
  with a detector of its own and needs neither this switch nor the model.
- **How an utterance is cut depends on the receiver.** Digital voice by call:
  P25, and D-STAR and DMR when a vocoder plugin is loaded, since without one
  their voice is silence and nothing is cut. Analogue by squelch, for a
  receiver whose squelch is set. Analogue with the squelch left open by a
  level detector: 20 ms frames, open at 10 dB over a noise floor that follows
  a quieter frame down with a 0.1 s time constant and a louder one up at no
  more than 3 dB/s, a 0.6 s hangover and 0.2 s of pre-roll. The constants and
  the measurement behind the 10 dB are in `core/transcribe/segmenter.h`.
- **WFM is left out** unless a receiver is chosen in, because broadcast FM is
  mostly music and Whisper writes lyrics nobody sang. raw, tetra and cw are
  never transcribed: complex baseband, a receiver with no audio, and Morse,
  which Whisper writes words for. `segment_for` in `core/rpc/server.cpp` is
  the rule.
- **Per receiver: auto, on or off.** Auto follows the rule above, on takes a
  receiver in whatever its mode, which is how a wfm talk station is chosen,
  and off leaves it out. A mode with no speech stays out whatever is asked.
- **The recogniser is whisper.cpp 1.8.3 on ggml's Vulkan backend**, in the
  engine process, on the engine's own GPU. No CUDA, ever: the engine is a
  Vulkan program, and CUDA's runtime is DLLs the static build cannot carry.
  The device is chosen by the engine's device name, passed by
  `tools/engined/main.cpp` as `WhisperOptions::gpu_hint`, because ggml
  enumerates every GPU it finds and this machine also exposes the Radeon
  integrated part, which is not supported. A hint that matches nothing is
  refused rather than guessed (`core/transcribe/whisper_runner.h`).
- **The model is downloaded on first use**, the first time the switch goes
  on, into `%LOCALAPPDATA%\Revenant\models`, verified by SHA-256 and never
  shipped in the installer. It is the project's first model-file dependency;
  `docs/clean-room.md` has the position and `core/transcribe/model_store.h`
  the pin.

### The wire

Four methods on `Session`, and two fields on `VrxStatus`:

- `setTranscription(on)` and `transcriptionStatus()`. **Engine-wide**, like
  `setDetectionThreshold`: one switch for every session, because there is one
  recogniser and every session sees the same receivers. The answer is the
  status after the change. `TranscriptionStatus` carries the model's state
  (absent, downloading, verifying, loading, ready, failed), the download's
  bytes, a sentence for an operator, the device the recogniser runs on, the
  receivers being transcribed, the queue depth, and since the engine started
  the utterances transcribed, dropped and rejected, and the last latency.
- `setVrxTranscribe(vrx, choice)`. Refused for a receiver that does not
  exist, and forgotten when the receiver goes. `VrxStatus.transcribe` reports
  the choice and `VrxStatus.transcribing` whether the engine is transcribing
  that receiver right now, which is the switch, the mode and the choice
  together. An older engine sends auto and false.
- `subscribeTranscripts(receiver)`. Every transcript from every receiver until
  the subscription is dropped. A transcript is the only copy of what was said,
  so it queues and evicts the oldest at 256, with `droppedBefore` counting what
  this subscription lost, as `subscribeDecoded` does.

A `Transcript` carries the utterance twice: `[sourceStart, sourceEnd)` in the
engine's source sample index, the clock `SpectrumFrame.start` and `Detection`
count in, so a client can put the text on the waterfall rows the speech was
on, and `[startSample, endSample)` at `sampleRate` in the receiver's own
stream. It carries the passband in absolute hertz as it was when the speech
was heard, the mode, the text (never empty), the recogniser's confidence and
no-speech probability, the call's fields for a P25 receiver (NAC, talkgroup
and source, kept from the last voiced chunk so the utterance that closes after
the terminator still has them; D-STAR and DMR carry none today), and the
latency from the end of the utterance to the text being ready.

**The source clock is new, for this.** `engine::AudioChunk::source_end` is one
past the last source sample of the engine block that produced a chunk, set by
`core/engine/graph.cpp` on every chunk, so the segmenter can map a stretch of
a receiver's audio back to the samples the spectrum was drawn from. It leaves
in the receiver's own filter delay. `tests/engine/test_engine_source_clock.cpp`
measured a keyed tone on a USB receiver at 48 kHz off a 1.152 MS/s source
mapping back 0.87 ms after its true onset, against 0.889 ms predicted from the
receiver's plan, which is far inside one waterfall row.
`core/engine/engine.h` has the arithmetic and what to subtract for millisecond
alignment.

An engine started without a recogniser answers `setTranscription` with a
status that says so in words. A client against an engine older than the block
gets all four calls refused as unimplemented and should say the engine does not
transcribe, never that it failed.

### Where it hangs, and on which threads

**Off the audio route, not a sink of its own.** A transcript tap,
`TranscriptTap` in `core/rpc/server.cpp`, sits on the receiver's `AudioRoute`
beside the listeners, so a digital voice receiver is decoded once whether
somebody is listening, it is being transcribed, or both: one P25 decoder or
one plugin vocoder handle per receiver, not two. A route lives while it has a
subscriber or a tap.

**Segmenting runs on the decode lanes.** A voice route already runs on a
decode lane, and it feeds the tap there straight after it queues the
listener's chunk. An analogue route's own work stays on the engine's
completion thread, so it posts the chunk to a decode lane and the segmenting
runs there. Either way the completion thread only copies. The segmenter
(`core/transcribe/segmenter.h`) resamples to Whisper's 16000 S/s, cuts on the
gate or the level, bridges gaps up to its hangover with silence so timing
holds, closes an utterance at a new tuning epoch so one never spans two
tunings, and cuts anything reaching 28 s so Whisper never sees more than its
30 s window.

**Recognising runs on the transcriber's own thread.** One worker, one
recogniser and one queue for every receiver, `core/transcribe/transcriber.h`,
because `whisper_full` is not reentrant on one context and a second worker
would need a second 1.6 GB copy of the model on the GPU. It runs at
`ThreadClass::SigId`, below normal and the lowest class `core/thread_role.h`
has: text made from audio somebody has already heard comes after decoding,
audio, the display and identification. The queue holds 32 utterances and a
full one evicts the oldest, because late text is worth less than current text.
Every utterance lands in exactly one counter: transcribed, dropped (submitted
before the recogniser was ready, evicted, emptied by the switch going off, or
abandoned by a recogniser that failed three times in a row), rejected as not
speech, or an error. The same thread runs the download, the verification and
the load, so none of them holds up the loop. Turning the switch off empties
the queue and discards the text of an utterance already being recognised when
it comes back, both counted as dropped, and keeps the model loaded; off and on
again retries a model that failed.

**Delivery goes through the loop.** The worker hands each transcript to a
pending queue of 256 and wakes the loop, which alone may touch a capability;
the loop copies it into each subscription's queue and sends one at a time per
subscription.

**Every 500 ms the loop reconciles** the receivers being transcribed against
the engine's (`kTranscriptReconcileNs`, `reconcile_transcripts`), and again
whenever the switch or a choice changes: new receivers taken in, removed ones
let go with their last utterance flushed, a retune's new passband picked up,
and a squelch set or cleared re-cutting a receiver by squelch or by level.
Taps go on only once the recogniser is ready, so a download in progress costs
the radio nothing. RDS companion receivers are never taken in.

### What the recogniser is told

Per call, in `core/transcribe/whisper_runner.cpp`: greedy decoding at
temperature 0 with no fallback, because the fallback ladder turns the worst
audio into six decodes and the most invented text; `no_context` on every call,
because consecutive transmissions are unrelated and a hallucinated line would
otherwise prompt the next; blank and non-speech tokens suppressed; flash
attention on; English, with language detection off. There is no control for
the language today.

Before a call each utterance is brought to -20 dBFS RMS after its mean is
removed, with the gain capped at +30 dB and the peak at 0.9, because Whisper's
log-mel front end applies a fixed offset after a relative clamp and is not
level invariant. After it, `core/transcribe/transcriber.cpp` rejects what is
not speech by four rules in order: whisper's own no-speech rule from
openai/whisper's `transcribe.py`, no-speech probability over 0.6 and mean
log-probability under -1.0 together; a run of one to eight words repeated four
or more times cut to one copy; empty text, punctuation or sound marks alone;
and the stock phrases of Table III in Baranski et al., arXiv:2501.11378,
rejected when the recogniser was not confident in them, since some of them
("okay", "thank you") are things people say on the air.

### What it costs, measured

On 2026-10-03, on the Ryzen 9 7950X and RTX 4090, with ggml-large-v3-turbo.

**Whisper alone**, Release, warm, median of five: a 5 s clip in 0.080 s, 62x
realtime, and a 15 s clip in 0.146 s, 103x. The model loads in 1.6 s. The
download, 1.62 GB, took 8 s on this line. `tests/transcribe/test_whisper.cpp`'s
hidden `[.speed]` case is the measurement.

**Beside the radio.** `revenant-loadtest --whisper-clip WAV` runs a thread in
the load test's process transcribing a 16 kHz mono clip back to back on the
engine's GPU for the whole run, which is the transcription queue with a
backlog that never empties; `--whisper-gap-ms` idles between calls to stand in
for one that is not backlogged. The model loads before the warm-up. On the
heavy scene from "Who runs what, measured" above, 2.16 MS/s paced, the P25
receiver and four nfm receivers on audio, sixteen probes, detection on, two
60 s windows after 8 s of warm-up, with the machine otherwise idle and Whisper
looping flat out: realtime 1.000 and 1.001; no samples lost, and no overruns,
re-anchors or dropped audio; 319 P25 LDUs, as without it; voice underruns 0
and 1, the one 1 ms long. What moved was timing on the GPU. Voice arrival
jitter p99 was 4.9 and 10.5 ms, maximum 19 and 52, against 3.2 and 3.4,
maximum 18 and 16, without Whisper; the GPU wait was 51 and 55 ms/s against
31 and 30. Live, on the RTL-SDR at 462 MHz with four nfm receivers, nothing
was lost and the GPU wait went from 20 to 26 ms/s.

**Where it does cost: a GPU-bound engine.** 20 MS/s, 64 channels, 32 nfm
receivers, unthrottled, so headroom is how many times faster than realtime the
engine ran:

| Whisper | headroom |
| --- | --- |
| none | 4.35 to 4.44x |
| looping flat out | 1.91 to 2.03x |
| 500 ms between calls, about 31% busy | 3.51 to 3.60x |
| 2000 ms between calls, about 10% busy | 4.20x |

Whisper running continuously halves the GPU headroom. Real use is bursty, one
call per transmission, which is the spaced rows. ggml hard-codes a Vulkan
queue priority of 1.0, the same as the engine's own queue in
`core/gpu/context.cpp`, so giving the recogniser a lower GPU priority would
need a patch in `vcpkg-overlays/ggml`; nothing does that today.

**Two more costs that are not time.** The utterance goes back to the device:
the log-mel transform runs on the host and its output crosses the bus into
ggml's buffers. The engine's promise that samples cross once is about the
source's samples, and this is audio the engine already returned going up a
second time, in ggml's buffers rather than the engine's. And
`revenant-engine.exe` grew from 8.3 MB to 66.3 MB, nearly all of it ggml's
embedded shaders; `docs/packaging.md` has what else did and did not change in
the payload.

### What is tested

`tests/rpc/test_rpc_transcribe.cpp` runs the server end to end with a fake
recogniser: a clear P25 call is one transcript, on the call's source rows and
frequency, with its talkgroup; an encrypted call never reaches the recogniser;
with the switch off or the receiver chosen out nothing is transcribed; and an
engine without a recogniser says so in words. `tests/transcribe/` covers the
model store without a network, the segmenter, the resampler, the queue and its
rules, and Whisper itself on speech made at test time by Windows SAPI, since
the tree holds no audio. The Whisper cases skip, saying so, when the model is
not on the machine, and `REVENANT_REQUIRE_WHISPER=1` makes that a failure.
`docs/ci.md` says what CI runs of it.

`revenant-engine --transcribe` turns the switch on at startup, for a headless
engine that should transcribe without a client asking.

## Call deadlines

Every `rpc::Client` call fails after a deadline with
`ErrorCategory::TimedOut` and the message `<call>: the engine did not answer
within N s`. Until 2026-11-03 a call waited as long as the engine took, and an
engine whose RPC thread stalled under load stalled every caller with it, the
phone gateway's event loop included.

| Calls | Deadline |
| --- | --- |
| Everything not listed below (`rpc::kCallDeadline`) | 5 s |
| `add_vrx`, `set_calibration`: they wait on a GPU that may be busy with speech to text (`rpc::kGpuCallDeadline`) | 15 s |
| `list_sources`, `open_source`, `close_source`, `set_transcription`, `capture_catalog`, `capture_search`, `capture_occupancy`, `start_timeshift_replay`, `vocoder_plugins`, `engine_plugins`, `signal_decoders`, `set_signal_decoder`, `set_plugin_receivers`, `subscribe_decoded`, `subscribe_wideband_decoded` (`rpc::kSlowCallDeadline`) | 60 s |
| Periodic polls, by the caller's choice (`rpc::kPollDeadline`) | 2 s |

How it works: `on_loop` races the call's promise against the loop's timer with
`exclusiveJoin`. When the timer wins the call's promise is dropped, Cap'n Proto
sends the engine a Finish, and an answer arriving later is discarded, so the
Client is left as it was and the next call is ordinary. Time spent queued
behind another caller's call counts against the deadline too.

`rpc::CallDeadline` overrides the deadline for every call its thread makes
while in scope. With `poll = true` the scope also waits at most once: after one
call inside it times out, the rest fail at once with TimedOut, so a tick of a
dozen polls against a stalled engine costs one deadline. `rpc::kOwnDeadline`
keeps the deadline that would apply without the scope (an enclosing scope's,
else the call's own) and changes only that. A spent poll scope anywhere around
a call makes it fail at once, and a timeout in a nested scope marks the outer
one. A call that could not even start because another caller's call holds the
Client says `still queued after N s behind another call the engine has not
answered`.

The desktop uses the same Client and so the same deadlines; nothing under
`ui/` opens a scope. `revenant-gateway`, a client of the engine on loopback,
does in `tools/gateway/radio.cpp`, and `is_slow_op` in `tools/gateway/wire.h`
lists the commands whose engine calls may take up to `rpc::kSlowCallDeadline`,
which run on a thread of their own.

TimedOut is not Disconnected. The connection may be fine and the engine busy,
so a poll skips a turn, and a supervisor decides how many in a row mean gone
(the liveness probe takes three, `kProbeTimeoutsDown`, in both
`tools/gateway/base/engine_link.h` and `ui/models/engine_link.cpp`). The
category is raised by the client alone and never crosses the wire.

Tested by `tests/rpc/test_rpc_deadline.cpp`, against `tests/rpc/stall_engine.h`,
an engine stand-in that stops answering on cue.

## Backpressure

Decided in `core/rpc/server.h` rather than discovered later.

A slow client must not grow a queue. At the shipped geometry a frame is 256 KiB
and the engine makes about 305 a second, so a client stalled for two seconds
would be roughly 150 MB behind if anything buffered on its behalf.

So: at most one frame in flight per subscription. A frame arriving while the
previous call has not resolved is dropped and counted, never queued. For a
waterfall that is the right answer regardless, since the newest frame is the
one worth drawing.

The counters that mean something are the server's. `Server::frames_sent` is
frames handed to a subscriber. `Server::frames_dropped` is frames a subscriber
was owed at the rate it asked for and did not get, from either of the two
places a frame can be thrown away: its previous call had not resolved, or the
loop thread had not drained the single-frame slot before the completion thread
filled it again. The second kind is charged once per live subscription, so
with several subscribers at different rates the total can exceed what any one
of them missed. Frames skipped by `everyNth` are in neither number, because
they are what the subscription asked for.

`Client::frames_received` is every frame this client was sent, including one
that arrives after an unsubscribe and has nowhere to go.

**`Client::frames_dropped` is structurally always zero, and this section used
to say it counted frames that arrived while the callback was still running.**
The correction is recorded rather than swapped out, because that is the
reading the name invites, and a UI that wires a status line to it ships
"0 dropped" however badly it stalls. The callback runs inline on the event
loop thread and `frame()` is not answered until it returns, so the engine
cannot start a second frame while the first is being handled, and the one
increment behind that counter is unreachable. `core/rpc/client.h` says so at
the declaration, and `tests/rpc/test_rpc_spectrum.cpp` pins the value at zero
against a subscriber slow enough to make the engine drop.

So a client cannot read its own losses off a counter. What it can read is
`SpectrumFrame::sequence`: it counts frames the **engine** produced, so the
distance between two arrivals says how many were made in between and not sent.
`ui/models/engine_link.h` derives three separate numbers from it.
`framesSkipped` is what `everyNth` asked the engine not to send, which grows
steadily on a healthy display and is not a loss. `framesDroppedByEngine` is
what the engine had at the rate asked for and threw away. `framesDroppedByUi`
is what that link replaced in its hand-off slot before the Qt thread came for
it. Three causes with three different fixes, which is why each is exposed on
its own and not only as the total `framesDropped` rolls up.

## Logging in

A connection holds an `Authenticator` and nothing else until it has passed the
engine's token. `Authenticator` has one method, `login(token :Data, holder
:Text, mode :LoginMode) -> (session :Session)` (the last two are the lease's,
below), and no radio on it at all, so there is no `Session` in an
unauthenticated caller's capability table to refuse. That is the difference
between "a Session that says no" and "no Session", and it is why this is a
bootstrap interface rather than a check at the top of every method: a check has
to be remembered by whoever adds the next method, and this does not.

**What this section used to say.** Until 2026-09-20 the "Not done yet" list
below opened with "**There is no authentication of any kind.** Not a token, not
a password, not a TLS client certificate. Anything that can open the port gets
full control of the engine." That was true and is not. It is retracted here
rather than deleted because `core/rpc/server.h` and the schema said it too, and
because the sentence that followed it, about the loopback default, still holds
for a reason the old text did not give.

### Where the token lives

`%LOCALAPPDATA%\Revenant\rpc-token`, resolved with `SHGetKnownFolderPath` and
not `getenv`: the environment variable is absent under a service and lies under
impersonation. Local and not Roaming, because a token identifying one machine's
engine must not follow a domain profile to another machine.

`revenant-engine` mints it on first run and prints the path, never the token.
The file is 64 lowercase hex characters and a newline, and its ACL is built
before `CreateFileW` and passed in `SECURITY_ATTRIBUTES` with `CREATE_NEW`, so
it grants this account and `SYSTEM` and inherits nothing. Setting the ACL after
writing would leave the token on disk under an inherited ACL for the length of
the write, which passes any check that only reads the final ACL.

`CREATE_NEW` rather than `CREATE_ALWAYS` for two reasons that are not caution.
Two engines starting at once: the loser is told the file exists, loads the
winner's and serves the same token, rather than clobbering a token the winner
has already handed to a client. And `CREATE_NEW` will not follow a symlink
somebody pre-placed at that path.

**Loading refuses a file anything else can read**, naming the principal, and
the refusal states the two recoveries because the operator reading it is
looking at a headless process that would not start: delete the file so a fresh
one is minted, or point `--token-file` somewhere private. `Administrators` is
allowed, because an administrator can take ownership whatever the ACL says;
`Users`, `Everyone` and `Authenticated Users` are not.

### Reading it and passing it

    type %LOCALAPPDATA%\Revenant\rpc-token

There is no `--print-token`. `revenant-engine`'s stdout is scrollback, a
supervisor's log and CI output at once, and a secret written to any of those
has left the machine.

`revenant-engine --token-file <path>` moves the file. Name one when the engine
runs as a service: under LocalSystem, `FOLDERID_LocalAppData` resolves inside
`C:\Windows\System32\config\systemprofile` and an operator's client cannot read
it. `revenant-engine --new-token` mints a fresh one over the existing file.

`revenant-ui` looks in three places, in order: `REVENANT_RPC_TOKEN` holding the
hex, `REVENANT_RPC_TOKEN_FILE` naming a file, then the default path. The
ordinary case, one operator with the engine and the window running as the same
account, needs none of them.

In C++, `core/rpc/token.h` is both halves of the file format in one translation
unit, compiled into `revenant_rpc_client` so the Qt process gets it too.
`Client::connect(address, port, token, mode, holder)` takes exactly 32 bytes
of token; the last two default to claim and empty. `rpc::write_private_file`
in the same header applies the token file's owner-and-SYSTEM ACL at creation to
any other secret, which is how the gateway's TLS private keys are written.
`ServerOptions::token` takes the same, and **empty is a `create()` failure
rather than "no authentication"**: an off switch is the thing that ends up on
by accident, so there is not one.

### What it does and does not change

It changes what a second process on this machine can do. It changes nothing at
all about a LAN. This wire is plaintext; TLS with client certificates was
refused as the wrong shape for one operator with one radio, and the consequence
is that a token crossing a routable interface is readable and replayable by
anything on the path. `bind_address` still defaults to `127.0.0.1`, off
loopback still means a tunnel, and `revenant-engine` prints a warning on stderr
when it binds anywhere else.

The comparison is constant time over the fixed length, after a length check.
Branching on the length leaks nothing, because the length is published in the
schema, in this file, and in the size of the file on disk. What the loop
protects is the **prefix**: a compare returning at the first wrong byte turns a
2^256 search into a 32 x 256 one. Whether that is measurable across loopback
under Windows scheduler jitter, from a separate process, against a
once-per-connection call, is doubtful, and it is not the argument. 256 bits of
entropy and the file ACL are what protect the token; the compare costs three
lines and means a future shorter token or a per-call check would be bad rather
than catastrophic.

**Rotating does not disconnect anybody.** A `Session` already granted is a
capability and capabilities do not re-check. An operator rotating because a
token leaked has to restart the engine to kill the sessions the leak already
bought.

**A second login on one connection succeeds**, returning another independent
`Session`. The caller has already proved it holds the token, so a second
capability grants it nothing it did not have, and refusing would need
per-connection state that capnp 1.4.0's `TwoPartyServer` does not offer: it
takes exactly one bootstrap capability and has no `BootstrapFactory`
constructor. A `SessionImpl` holds a reference to the server and a login
number, so minting one per login costs nothing and two of them cannot disagree
about the radio. What they can differ in is what they own: each takes the
receivers it created with it when it ends, which is "Receivers belong to the
session that made them" below.

This paragraph used to say "`SessionImpl` is stateless, its only member a
reference to the server". The login number arrived with the receiver lifetime
rule on 2026-09-22.

**A client pipelines.** `core/rpc/client.cpp` sends `login` and takes the
`Session` off the unresolved promise, so `Session` calls travel behind the
login rather than after it. When login fails, Cap'n Proto breaks that
capability with login's own exception and every call on it fails with that
exception without the engine's `Session` implementation being entered.
`tests/rpc/test_rpc_auth.cpp` proves the second half by sending `addVrx` behind
a bad token and then asking the engine whether a receiver appeared.

`connect()` now round-trips, which it did not before: the bootstrap capability
is lazy, so until this landed `connect` returned the moment the TCP connect did
and nothing was exchanged. It waits for the login answer, so a wrong token is a
connect failure carrying the engine's refusal.

**A wrong token is permanent and the failure says so.** `Error` carries an
`ErrorCategory` as of 2026-09-21. A token this engine will not take, a token of
the wrong length, and a token file that cannot be read or holds something that
is not hexadecimal are all `Unauthenticated`; nothing answering at the address
is `Unreachable`, and that includes the token file not existing yet, because the
engine mints it on its first run and a client started first finds no engine and
no token for one reason. `ui/models/engine_link.cpp` backs a refused credential
off to ten seconds and presents an absent engine as "waiting for an engine at
127.0.0.1:17690" rather than as a syscall.

The two are separated by how far the handshake got and not by what the message
said. `ClientImpl::run` records a phase as it walks the handshake, and the phase
decides: a throw before the stream connected is `Unreachable` whatever kj called
it, and a `FAILED` during login is the token, which is login's only documented
refusal. A `DISCONNECTED` during login is an engine that died mid-handshake and
stays `Disconnected`, because that is worth asking about again.

**This entry used to read "A wrong token is permanent and `core/error.h` cannot
say so. `Error` has a message and an originating API code and no category, so
`ui/models/engine_link.cpp`'s reconnect supervisor cannot tell a refused token
from a server that is not up yet except by matching on message text, and it
retries both. Widening `Error` with a category is the right fix and touches
every user of `Expected` in the tree."** It did not touch every user. The
category sits on `Error`, so it reaches every `Expected` in the tree by
construction, and it defaults to `Unclassified` so the roughly eleven hundred
`fail()` sites whose sentence is already the whole answer did not have to be
visited and guessed at.

**What a category survives is narrower than what it carries, and the narrowing
is the protocol's.** `capnp::rpc::Exception` is a reason, a four-value type and a
trace, with no detail blob, so nothing can be carried beside the type.
`server.cpp`'s `to_exception_type` maps `Disconnected`, `Overloaded` and
`Unimplemented` onto kj's three and everything else onto `FAILED`;
`client.cpp`'s `translate` maps them back, and `FAILED` becomes `Unclassified`
because that is what `rpc.capnp` says it means. `Unreachable` and
`Unauthenticated` never cross: a client generates both locally, at the point
where it failed to reach or failed to log in.

So a refusal a client has to **act** on is a result field in the schema and not
an exception. `rpc.capnp` argues this under its own `Exception` struct:
exceptions should not be used to flag conditions a client is expected to handle
in an application-specific way.

## One user at a time: the lease

The owner's decision, 2026-11-03, specified in
`docs/superpowers/specs/2026-11-03-single-user-engine-design.md`: once a client
is using the engine, it is that one user or nothing. `login` takes two more
arguments, `holder :Text` (who is asking, shown to the next client refused)
and `mode :LoginMode`:

- `claim` takes the lease if it is free, or joins it when the holder text is
  the same. Otherwise login is refused with `in use: <holder> since <time>`,
  the time ISO 8601 local with its offset (`2026-11-03T14:05:09-05:00`). The
  text is fixed because clients parse it. `core/rpc/client.cpp` does not mark
  this refusal `Unauthenticated`: the token was good.
- `takeOver` takes the lease whoever has it. Every receiver-event subscriber
  of the old holder is sent `VrxEventReceiver.leaseLost(newHolder)`, then the
  old holder's connections are closed, after the notices are answered or two
  seconds, whichever is first. In between, its sessions are refused every
  call except `leaseStatus`, with "the engine was taken over by <holder>, and
  this session no longer holds it". The receivers stay: the new holder inherits
  the radio as it is. On the client, `Client::on_lease_lost` delivers the notice.
- `observe` takes nothing. The session may call `info`, `listSources` and
  `leaseStatus`; every other call is refused with "observing only". For
  probes and an idle gateway.

An older client sends neither field, which reads as `claim` by "unknown
client". The client library's `Client::connect` takes the mode and holder as
defaulted parameters, claim and empty, so every caller written before the
lease joins one "unknown client" lease and keeps working until it says who it
is.

**The lease is joined by holder text, across connections.** The spec says a
lease belongs to one connection, and that the sessions of the web gateway, since
removed, share one. They did not: every `rpc::Client` is its own connection.
So a claim with the holder text of the current lease joins it from any
connection, and a takeover closes every connection carrying one of the old
holder's sessions.

**It ends when the holder's last claiming session goes**, which includes every
connection carrying one closing, a crash included, or on a takeover. Never on
a timer. Ending without a takeover removes the receivers clients opened with
`addVrx` and did not `keep`; receivers a plugin or the trunk follower opened
stay with their opener.

**Per connection.** The server no longer uses `TwoPartyServer::listen`, whose
single shared bootstrap could not tell one connection from another.
`ServerImpl::accept_loop` gives each accepted stream its own `TwoPartyServer`
and an `Authenticator` carrying the connection's number, and erasing that
entry is how a takeover closes a connection.

**The check is in `SessionImpl::dispatchCall`**, once, for the reason the
login section gives against a check at the top of every method.

## Receivers belong to the session that made them

SUPERSEDED 2026-11-03 by the lease above. A receiver no longer goes with the
session that created it: any session of the lease holder may list, tune,
subscribe to and remove every receiver, including ones another session, a
plugin or the trunk follower opened, and a session leaving takes nothing while
its holder still has another. `creatorSession`, `ownedByCaller` and
`ownerKind` are still reported, as provenance. What follows is the rule as it
stood from 2026-09-22.

The owner's decision, recorded 2026-09-22: a receiver belongs to the session
that created it and is removed when that session ends, unless it was created
with `keep` on `addVrx`. A desktop operator's crashed window takes its
receivers with it; a headless recorder asks for `keep` and its receivers
survive a client restarting.

**A session ends when its `Session` capability is released**, which covers
every way a client can leave: dropping the capability, closing the connection,
the process dying with the socket open, and the server itself stopping.
capnp 1.4.0's `TwoPartyServer` has no per-connection hook, as the login section
above says, but it does release everything a connection exported when the
connection goes, so `SessionImpl`'s destructor is the one event that happens
exactly once for each of those. It calls `ServerImpl::end_session`, which
removes the session's own non-kept receivers through the same path `removeVrx`
takes: an audio subscriber on one is sent `ended()` with the reason, and its RDS
decoder goes with it.

**Ownership is creation and nothing else.** A session that retunes or listens
to another session's receiver does not come to own it, and the reap leaves it
alone. Nothing stops one session removing or retuning another's receiver
either: the rule decides what happens when a session ends, and a receiver is
engine-wide state in every other respect, for the reason the RDS region section
gives. A receiver the host process added directly, with `Engine::add_vrx`, has
no creator on this wire and is never reaped.

**`VrxStatus` says whose a receiver is.** `creatorSession` is the creating
login's number, counted from one and never reused for the life of the server;
zero means the host added it. `kept` is the flag. `ownedByCaller` compares the
creator against the session asking, which is what a client wants and could not
otherwise work out, since it holds no session number of its own. A kept
receiver goes on naming a session that has ended.

Measured with `tests/rpc/test_rpc_lifetime.cpp` on 2026-09-22 against the RTX
4090: the first `vrxIds` a surviving client sent after the other client's
destructor returned already listed neither of the departed session's two
receivers. The cases poll with a ten second deadline regardless, because how
soon the server notices a closed socket is a property of the loopback stack
and not of this code.

**A receiver the engine removes on its own goes the same way.** A front-end
retune removes one whose centre falls outside the new span, and
`setSourceCenter` drops its ownership record along with its subscriptions
before answering. `closeSource` clears every record, because every receiver
goes with the source.

WHAT THIS PARAGRAPH USED TO SAY, under "What this does not do": "A receiver the
ENGINE removed on its own, which a front-end retune does to one whose centre
falls outside the new span, leaves its ownership record behind until its
session ends, when the removal is attempted, refused and dropped." True until
2026-09-23, when the server started reading the engine's list of removals.

## Not done yet

**No session persistence.** Nothing here saves or restores a set of receivers.
A client reconnecting starts from whatever the engine currently holds, and an
engine restarting starts empty. Saved sessions are a client-side or a
schema-side feature and neither exists.

`revenant-ui`'s bookmarks are not that and do not close this entry.
A bookmark is a frequency, a mode and a passband under a name, recalled when an
operator picks it; it restores nothing on its own and `ui/models/settings.h`
still refuses to bring a receiver back at startup. What is missing here is a
SET of receivers coming back without being asked for, which is the thing a
headless recorder would want and which no client offers.

**WHAT THIS ENTRY USED TO SAY, and it was answered the same day it was
written.** It read "A retune drags every receiver with it, and nobody has
decided whether it should", and set out the alternative and the decision it
needed: whether "can no longer reach it" means outside the span or outside the
receiver's own passband.

Decided and shipped. A retune rebases every receiver to hold the absolute
frequency it was tuned to, and one whose CENTRE falls outside the new span is
removed. The centre and not the passband, because the centre is the frequency
somebody typed or clicked. `setSourceCenter` lists every receiver it removed,
and ends their subscriptions with a reason; see "The front end can be pointed
somewhere else".

**WHAT THIS ENTRY USED TO SAY, and the owner decided it on 2026-09-22.** It was
headed "A receiver outlives the client that created it, and nothing reaps one
whose client died", measured a `taskkill /F` leaving its receiver behind for
good, and went on: "Whether that is a leak or a feature is an open decision
rather than an oversight. A headless recorder wants receivers to survive a
client restarting, and a desktop operator wants a crashed window to take its
receiver with it." The decision is both, chosen per receiver, and it shipped:
see "Receivers belong to the session that made them" above.

The entry then said the only recovery was `revenant-ui` polling `vrxIds` and
offering to release what the window was not on, deliberately not as a reaper
"because nothing here says who created one". That was true of the wire at the
time and is not now: `VrxStatus` carries `creatorSession`, `kept` and
`ownedByCaller`. The window's action still works unchanged, and what it finds
has narrowed to kept receivers and other live sessions' receivers, because a
crashed window's receivers are gone before it could report them.

**Only starting a source is still the host's, and that is `run()` being a
blocking call rather than a gap in this wire.**

**This entry used to read "`Session` lists sources and reports whether the
engine is running, and has no method to open one, start it or stop it. An
engine is configured and started by whatever process hosts it."** Then, on
2026-09-20, it read **"What is still absent is opening, starting and stopping a
source. Those are the host process's business and an engine owns one source for
its life, for the reason `Engine::open_source` gives."** `setSourceCenter` and
`sourceCanRetune` retired the first of those, because the gap it described as a
deferred nicety turned out to be the biggest usability problem the program had:
the source centre was fixed at launch, so every change of band was a process
restart that took the operator's receivers, their waterfall history and their
audio with it.

`openSource` and `closeSource` retire the second. The reason it gave was real
rather than an excuse, and it was dealt with rather than waived: an engine owned
one source for its life because `Engine::open_source` sizes the grid and the
ring against the source's rate and nothing could take either down.
`Engine::close_source` can.

What is left is starting, and it is not a method this wire is missing.
`Engine::run` blocks for the length of a stream on a thread this service does
not own, so the host runs it. `tools/engined/main.cpp` loops on it: `run()`
returns when the stream ends, and `EngineInfo::sourceEpoch` is what tells that
loop whether a client changed radios underneath it or the source simply ran out.
`has_source()` alone cannot, because a close followed immediately by an open
looks like a source that is open and running. Since 2026-09-23 only the
command line's source running out ends the process: a recording a client opened
that plays to its end stays open, ended, and the engine waits for the client
to close it or open another, so the window that opened it can go back to the
radio without restarting the engine.

**The engine can start with no source at all.** `revenant-engine --no-source`
binds its port, prints the same startup lines ending in `listening on`, and
serves a session with nothing open until a client calls `openSource`. That is
the state `closeSource` leaves, so a client polls through it the same way:
`sourceDescriptor` answers `open = false`, `EngineInfo` has a `sourceRate`, a
grid and a `sourceEpoch` of zero, and `subscribeSpectrum` is refused until a
source is open. With no command-line source there is nothing whose end can
stop the process, so it serves across every `closeSource`, every `openSource`
and every client recording that plays out, and ends on Ctrl-C or `--duration`,
which counts whichever source is open. It is a flag rather than what an empty
command line means, because somebody who types `revenant-engine` alone has
usually forgotten the URI; that is still refused, and the refusal names
`--no-source` beside `--list`. Passing both a URI and `--no-source` is refused
as well.

A client connecting to one of these reads `sourceEpoch` 0 and then, after its
own `openSource`, 1. That first move is a new stream like any other and has to
be treated as one: resubscribe the spectrum, rebuild the axis. A client that
keeps "not seen yet" as an epoch of 0 of its own will take 0 to 1 as the
epoch it connected on and never subscribe, because before `--no-source`
`revenant-engine` had always opened a source before it listened and so never
reported 0 to anybody.

A fresh `Engine` reports an empty grid now too. Until `--no-source`, an engine
nobody had opened a source on was never served, and `EngineInfo::grid` on one
held `dsp::GridParams`' canonical M=64 D=32 rather than the zeros
`Engine::close_source` writes. `Engine::create` zeroes it the same way, so a
client cannot tell an engine that has never had a source from one whose source
was closed, which is the point: the answer to both is "open one".

### What a source change costs, which is more than a retune

Closing a source is not a bigger retune. A retune keeps the stream and moves one
constant; this ends the stream. Every one of these is gone when `closeSource`
returns, and the client re-establishes them:

- **Every receiver**, with its audio, its passband and its RDS decoder. A
  receiver's centre is an offset from a baseband whose meaning was the closed
  source's, so carrying one forward would place it at a plausible offset from the
  wrong centre, and a receiver at the wrong absolute frequency looks exactly like
  a working one.
- **Every subscription.** An audio subscriber is told, through `ended()`, with
  the reason naming the close. A spectrum or passband subscriber finds out by the
  frames stopping, which is the shape those two already have and is why neither
  grew an `ended()` for this.
- **The detector**, and any threshold set on it. It is sized in bins against the
  old geometry; fed the next source's frames at a matching bin count and a
  different bin width it would report tracks at frequencies that do not exist.
- **The server's own sink state.** `sink_installed_` is sticky, so without this
  the next `subscribeSpectrum` would skip `ensure_sink` and hand back a
  subscription nothing feeds. `ServerImpl::release_source_state` is the whole
  teardown and it runs before the engine's, so every sink is detached while the
  graph it names still exists.

**And the sample indices start again.** `EngineInfo::sourceEpoch` is the only
thing separating the new stream's index zero from the old one's. Read it on every
poll, compare it for equality, and re-derive rather than adjust: there is no
offset between two streams, because the gap between them is however long an
operator spent choosing a radio. A client that ignores it lines up audio from one
radio against a spectrum frame from another and finds the arithmetic consistent,
because both are honest indices into streams nothing said were different.

`openSource` is refused when a source is already open, and that is deliberate
rather than a missing convenience. A replace that failed on the new URI would
have destroyed the working source already, and the client would hold a two-valued
answer to a three-valued question. Two calls means a failed open leaves an engine
with no source, which is a state the client asked for and can see.

Both calls run on the event loop and block it: one named device opened or closed,
which is what `setSourceCenter` already does there. `core/rpc/server.cpp` has the
measurement and what would change it. `listSources` is the one engine-facing call
that gets a worker thread, and the reason is its own shape rather than a general
rule: it opens every index, including ones with nothing behind them, and pays a
libusb timeout per absent dongle.

See "The front end can be pointed somewhere else" above for what a retune
does and does not move.

**`SourceDescriptor` carries what a picker configures with.**

This entry used to read: **"`SourceDescriptor` is four fields of
`source::SourceCapabilities`. The tune ranges, the gain stages and the sample
format are not on the wire. A picker
needs to list what exists before it needs to configure one, and adding fields
to a schema is the cheap direction."** The cheap direction was taken. Listing
what exists was enough while the source URI was a command-line argument;
`openSource` made the configuring half reachable, and a client that can open a
device but cannot be told what the device accepts has to guess or ask the
operator to type a URI.

On the wire now: the notes, the tune ranges, the discrete rates with the min and
max, the native format and its bit width, the gain stages with their discrete
steps and whether each has an auto mode, the flow control, and a recording's
seekability and length.

Three of those are worth reading the schema's notes on before using them.

**`gainStages` is a list and not a number.** An R820T has one tuner gain with 29
discrete steps, an Airspy has three separate stages, a file has none. Flattening
those to a percentage is how a client comes to offer a control the device does
not have. `stepsDb` empty means continuous and populated means the stage takes
nothing else, so a client that ignores it shows the operator numbers the device
never took.

**`sampleRates` empty means continuous between `minRate` and `maxRate`,** and the
RTL-SDR is neither shape: its rate is a 28.8 MHz clock over an integer, so it is
discrete and far too dense to list. The backend reports bounds, the device
rounds, and `configure()` reads back what it landed on.

**`flow` decides how `realtimeFactor` is read,** which is why it is here rather
than left to a client to infer from the backend name. On a Demand source
`sourcePacedBy` is the setting that matters and a zero means the source runs as
fast as the machine retires it; on a Paced source that setting is ignored and a
factor below 1.0 is the ring refusing samples. Reading the factor without knowing
which of the two this is names the wrong component, which is the failure the
field exists to prevent.

Left off deliberately, because nothing reads them: `preferredBlockSamples`, since
block size is an `EngineConfig` field fixed before this wire exists;
`clockSources`, since no backend's URI grammar takes one; `timestampAccuracyNs`,
since nothing displays it; and `ResolutionRequest`, which is real and belongs to
whichever change teaches the engine to size a transform from it.

An inverted range, high below low, is dropped on the way out rather than carried.
That is `Engine::source_tuning`'s filter for its reason: a backend that could not
describe its tuner leaves an inverted entry rather than guessing, librtlsdr has
no driver for a tuner it did not recognise, and carrying the pair would offer a
client a control that refuses everything.

**No shared GPU texture handle.** Frames cross by copy, at the cost measured
above. This is the deferred optimisation, not a gap in correctness.

**Two conditions the engine knows about and this wire does not carry, from a
list that used to be five.**

This entry used to read **"Five conditions the engine knows about and this wire
does not carry. Kept as a list rather than fixed one at a time, because the
shape is the point: each is something the engine detected, counted or
substituted, and no client can see it."** Three of the five are gone. Working
through them one at a time is exactly what the entry said not to do, and it was
right about two of them and wrong about the third in a way only a fix would have
found.

**Carried now.** `SourceStats::vrxRetuneRefusals` and `SourceStats::frameStalls`
cross on the message this wire already polls once a second.
`Engine::graph_conditions` is the accessor and `engine::GraphConditions` is the
struct, which is separate from `source::SourceStats` because that one is the
SOURCE's and neither of these is a loss the source could know about.

The refusal counter is the one that matters. `setVrxParams` answers success as
soon as the control op is queued, the graph applies it at the next block
boundary, and a stage that will not take it counts one and leaves the receiver
where it was, so what a client saw was a successful call and a receiver that did
not move. It is required to stay at zero, which is why it has never bitten, and
that is exactly the kind of requirement that stops being true quietly. Read a
non-zero value as a defect rather than as a condition to handle: `engine::place`
refuses a placement the demodulator cannot carry before the op is ever queued, so
a refusal here means placement and the stage disagree.

`frameStalls` has to be read beside `SourceDescriptor::flow`. It is expected on a
Demand source, where waiting IS the backpressure, and a warning on a Paced one,
where the next thing to move is `overrunEvents`. A client that draws it without
the flow control reports the healthy case as a fault on every file and every
synthetic scene.

**Was never true, and the fix is what found it.** The entry used to read
**"`Server::frames_dropped` is one server-wide counter charged for every spectrum
subscriber at once, and `core/rpc/server.cpp` admits it over-counts. A slow
client's drops appear on a fast client's status line. Audio has the
per-subscription counters this lacks, in `AudioStats`."** The second sentence
cannot happen. `Server::frames_dropped` never crosses this wire: it is a host
accessor, `revenant-engine`'s status line and one test are its only readers, and
no client has ever been able to see it. A client's own drops are exact and always
were, from `SpectrumFrame::sequence` jumping by more than the `everyNth` it asked
for, which is what `ui/models/engine_link.cpp` counts and publishes as
`framesDroppedByEngine`. What is true is narrower and is what the server's own
comment says: the host-side counter over-counts **only** when two subscriptions
ask for different rates, because the filter that ran was the gcd of both.

**Still absent, both with a reason rather than a plan.**

The recording's own counters. `AudioEgressStats` carries drops, trims,
discontinuities, silence inserted over a gap and a faulted backend, and none of it
crosses, because there is no recording surface on this wire at all. An engine
writing a WAV for a remote client reports nothing about that file. This one is
not a field to add: it needs a recording to exist on the wire first.

What an RTL-SDR landed on at OPEN. `configure()` in
`core/source/rtlsdr_source.cpp` reads the achieved rate, centre and gain back from
the device and substitutes them for what was asked, which is correct; what nothing
states is the DIFFERENCE. It is deliberately not a field, because the asker
already holds both halves: `openSource` is given a URI the client composed, and
`EngineInfo::sourceRate` and `sourceCenter` are what the device took. The picker
in `ui/` compares its own `SourceChoice` against them. A wire field would be the
engine re-deriving a request the client never forgot.

**The two processes are paired in CI now, and what is left is narrow.** This
entry's heading used to read "Nothing pairs the two processes automatically,
and CI never builds the client" until 2026-09-22, and before that it said
nothing served or drove the wire at all. Both headings are retired; the
paragraphs below say what replaced each.

What exists: `tools/engined` builds `revenant-engine`, which links
`revenant_rpc_server`, binds a port, prints it, and serves a real engine until
`--duration` expires, with the source its command line names or, under
`--no-source`, with none until a client opens one. The port defaults to 17690, which is `revenant-ui`'s
default, so the two meet with neither being told a port; `--port 0` binds a
free one for a second engine on the machine.

Since 2026-09-27 the client starts that engine itself when it has to. When
nothing answers on 127.0.0.1 or localhost and `revenant-engine.exe` sits
beside `revenant-ui.exe`, which is where the installer puts it, the window
starts it `--no-source --pace 1` inside a Job object that ends it with the
window, crash included, and then reopens the radio opened last or, on a first
run or a refused reopen, shows the radio panel. An engine somebody started
themselves is never touched: nothing is started while anything answers on the
port, and no radio is reopened on an engine the window did not start.
`core/launch/engine_start.h` has the rules and `core/launch/engine_launcher.cpp`
the process; they live in `core/launch` so `revenant-gateway` shares them, and
`ui/models/engine_start.h` and `ui/models/engine_launcher.h` forward to them. `ServerOptions::port` in the
library stays at zero, which is what the suite needs.

The bind is exclusive, and kj's own `listen()` is not. kj sets `SO_REUSEADDR`,
which on Windows lets a second socket bind a port another is listening on:
with the fixed default, a second engine printed `listening on
127.0.0.1:17690` beside the first and served. `core/rpc/listen.cpp` binds with
`SO_EXCLUSIVEADDRUSE` instead, so the second is refused with `WSAEADDRINUSE`,
and an engine restarted while its old connections sit in `TIME_WAIT` still
binds, measured on 2026-09-22. `tests/rpc` binds an ephemeral loopback port per case,
connects a real `Client` and drives a real engine through it. A channel centre
that is not a whole hertz is compared against what the engine holds rather than
against the other end of the wire, every demodulator mode round-trips (the
list in `tests/rpc/test_rpc_session.cpp` is thirteen long with sam; this said
"all eight" until then), an
unknown ordinal is refused, `everyNth` decimates, a second subscription
replaces the first, and a client disappearing mid-stream takes its subscription
and nothing else. Backpressure has its own case: it delays the callback by the
25 ms it names, against a frame interval the same case puts at 6.8 ms, then
asserts that `Server::frames_dropped` rises, that the sequence numbers that did
arrive skip forward by more than one rather than draining a queue in order, and
that `Client::frames_dropped` stays zero because the callback runs inline inside
`frame()` and the engine cannot start a second frame while the first is being
handled. The two-runtime arrangement this document argues for has been built as
well: `ui/build/vs/RelWithDebInfo/revenant-ui.exe` imports five Qt DLLs plus
`MSVCP140.dll`, `VCRUNTIME140.dll` and the `api-ms-win-crt-*` forwarders,
checked with `dumpbin /dependents` on 2026-09-19, and `client.obj` in that
project's object tree is `core/rpc/client.cpp` compiled `/MD`.

The two processes run together as well. `tests/twoprocess` is a small CMake
project of its own that compiles `core/rpc/client.cpp` `/MD`, the way `ui/`
does, into a client that logs in, lists sources, takes spectrum frames and a
receiver's audio, and tears down; `scripts/two-process-smoke.ps1` starts the
`/MT` `revenant-engine` with `--port 0`, reads the port it prints and runs that
client against it. `two_process_no_source` runs the same pair with the engine
started `--no-source`: the client checks nothing is open, opens the synthetic
scene over the session, takes spectrum and audio, closes it, sees nothing open
again, opens it a second time and takes spectrum and detections, and the
script checks the engine process is still running afterwards. CI's `two-process` job runs both
against the engine binary that ships, and CI's `ui` job configures and builds `ui/` with warnings as
errors, so a change to `core/rpc/client.cpp` or to the schema that breaks the
`/MD` build stops the line. `package` and `release` wait for both.

**WHAT THIS PARAGRAPH USED TO SAY, until 2026-09-22:** "What has not happened:
nothing in the tree runs the client and the engine as two processes. Every RPC
case puts the engine, the server and the client in one address space ... CI does
not configure `ui/` at all: `.github/workflows/ci.yml` runs the `ci` and
`headless` presets from the root and both stop at the engine tree". Both halves
were answered by the change that added `tests/twoprocess` and the two jobs. The
in-process part of it is still true of `tests/rpc`: every case there shares one
heap between engine, server and client, which is why the two-process job exists
rather than a reason to doubt it.

What is still absent: nothing binds off loopback, which is still the right
default now that there is a token, because the wire is plaintext and a token
crossing a network is readable and replayable. Nothing exercises the
off-loopback warning `revenant-engine` prints either: it is a property of that
program's stderr rather than of this library, and would need another CTest
entry.
