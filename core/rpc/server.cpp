// The engine side of the wire.
//
// server.h states the threading and the backpressure contract and this file
// is what has to hold them up. Five decisions it had to make on its own, the
// first of them against what the header asks for, each one a place where the
// obvious implementation is wrong.
//
// THE SINK CANNOT USE kj::Executor::executeAsync, WHICH THE HEADER ASKS FOR
//
// kj::Executor::send() does `event.replyExecutor = getCurrentThreadExecutor()`
// for every asynchronous request, and getCurrentThreadExecutor() requires the
// calling thread to be running a kj event loop. The engine's completion
// thread is not, so executeAsync throws "No event loop is running on this
// thread" rather than delivering anything. The other direction is no better:
// the promise executeAsync hands back belongs to the requesting thread, and
// dropping it cancels the work instead of detaching it, so there is no
// fire-and-forget shape of that call even from a thread that does have a
// loop.
//
// executeSync does work from a loopless thread, and it is still the wrong
// answer. It blocks its caller until the loop thread reaches the work, and
// its caller here is the thread retiring GPU readbacks. The loop thread owes
// that thread nothing in return: it is serving every other client on the
// socket, so whatever the slowest of them asked for is what the completion
// thread would be parked behind.
//
// So the hand-off is a single-frame slot plus kj::newPromiseAndCrossThreadFulfiller,
// which is the kj primitive that is explicitly safe to fire from a thread
// with no event loop and which does not block the firing thread. The sink
// stores the frame and rings the bell; the loop thread drains and fans out.
// The executor is still captured at startup, because a cross-thread promise
// holds a bare reference to the executor of the thread that created it.
//
// THE ONE CALL THAT OPENS HARDWARE DOES NOT RUN ON THE LOOP THREAD
//
// Session::listSources calls source::describe_sources(), which
// core/source/registry.h says costs more than enumeration because some
// backends must briefly open a device to answer. For the RTL-SDR backend that
// reaches rtlsdr_open, a libusb open, claim and reset. Run on the loop thread
// it dispatched nothing for the whole of that: no other client's calls, no
// spectrum fan-out, and not the shutdown fulfiller stop() waits on. One
// dongle's enumeration held up everything the server does, which is this file
// arguing against executeSync directly above and then doing the same thing
// itself.
//
// It runs on a thread of this file's own and the listing comes back through
// kj::newPromiseAndCrossThreadFulfiller, the same primitive the sink uses.
// The alternative kj offers, AsyncIoProvider::newPipeThread, was not taken
// for three reasons. It hands back a byte pipe, so a
// std::vector<SourceCapabilities> would have to be serialised and parsed
// again to cross one thread boundary inside one process. It starts a thread
// per call, so two clients asking at once would open the same dongle twice
// and each would be told the other process has it. And kj::Thread's
// destructor joins, so dropping the returned PipeThread on the loop thread
// would block the loop on exactly the device open being moved off it.
//
// One worker and one queue, so the listings stay serialised the way the loop
// thread serialised them before. stop() closes the queue and joins that
// thread before it ends the loop, so no listing is ever fulfilled at an event
// loop that has gone.
//
// THE COPY IS LOAD-BEARING, NOT DEFENSIVE
//
// engine::SpectrumFrame::power_db is valid for the duration of the sink call
// and not after. With an asynchronous hand-off the loop thread reads the
// frame long after that call has returned, so the copy on the completion
// thread is what makes the whole arrangement legal rather than a precaution
// that could be optimised away.
//
// The allocation behind the copy is not load-bearing. It used to happen once
// per frame on that same completion thread, and the displaced frame's bins
// were freed inside the lock the loop thread waits on. The buffers are pooled
// instead. At most three exist: the engine has one completion thread
// (core/engine/scheduler.h), so one buffer is being filled, one is waiting in
// the slot and one is being fanned out. Not measured. Nothing in this tree
// counts allocations on that thread, so the change rests on the argument and
// not on a number.
//
// THE SINK OUTLIVES THE SERVER, ROUTINELY
//
// engine::Graph::set_spectrum_sink queues a control operation and a dispatch
// already in flight keeps a shared_ptr to the previous sink. Clearing the
// sink therefore does not mean the callable is dead. The callable reaches the
// server through a heap-allocated gate it co-owns, and stop() closes that
// gate under its lock, so a late call finds a null owner instead of freed
// memory.
//
// ONE SERVER PER ENGINE IS ENFORCED HERE BECAUSE NOTHING ELSE CAN
//
// server.h requires create() to reject a second server on one engine, and
// engine::Engine has no way to ask whether a spectrum sink is already
// installed: set_spectrum_sink replaces silently. The file-scope claim list
// below is the only place that question can be answered.
//
// THE DETECTOR LIVES HERE, NOT IN THE ENGINE, AND IT IS BUILT ON DEMAND
//
// core/detect/detector.h works on spectrum frames and nothing else, and this
// server already receives every one of them. There is no detector on
// engine::Engine and no Engine method that returns tracks, which
// docs/detection.md lists as one of the things click-to-tune is waiting for;
// tools/cli/main.cpp solves it by owning a Detector beside its own spectrum
// sink, and this is the same arrangement one process further out.
//
// It is built at the first detections or setDetectionThreshold call rather
// than at startup, the same way the listing thread is started at the first
// listSources. A detector is not free: core/detect/detector.h budgets its
// per-frame accumulation and its ten-a-second decision against 65536 bins,
// and a headless engine feeding a recorder should not pay either of them for
// a track list nobody has asked to see.
//
// WHAT THE LAZY BUILD DOES NOT DO IS GIVE THE COST BACK
//
// That saving lasts until the first client asks and no longer. detecting_ is
// set once in ensure_detector, and short of stop() the only thing that clears
// it is a consume() that refuses a frame, so from that first call the sigid
// lane runs accumulation on every frame it is not shedding and a decision ten
// times a second for the life of the Server, whether or not anyone is still
// reading the list. The saving is for a server nobody has ever asked, not for
// one that is idle now. Measured on 2026-09-19 with revenant-cli over this
// project's 8192-bin test geometry, the pair cost 0.201 ms per frame, which
// the same run put at 0.7% of one core at that frame rate; detector.h has the
// figures at the shipped 65536.
//
// WHAT THE THIRD SENTENCE USED TO SAY: "from that first call the completion
// thread runs accumulation on every frame". THE SIGID LANE, on the members,
// has where it moved on 2026-09-23 and why.
//
// Deliberate, because the alternative resets state that is not the
// disconnecting client's to reset. detections is a poll rather than a
// subscription, so there is nothing to count: a client that asked once is
// indistinguishable from one polling ten times a second, and a dropped
// connection says nothing about whether detection is still wanted. Tearing
// the detector down at the last of them would throw away two things nobody
// asked to lose. Track ids are issued from one and never reused, which is what
// lets an id in a log name one signal for the life of the process, and a
// rebuilt detector numbers the same signals from one again. The detection
// threshold is engine-wide and the operator's, per docs/detection.md, and a
// rebuild silently puts it back to the default. A display that reconnects,
// which is the ordinary case rather than the exception, would do both.
//
// ONE LOCK AROUND THE WHOLE DETECTOR, AND A PUBLISHED COPY FOR THE POLLS
//
// The detector is written on the sigid lane, a thread of this server's own at
// below-normal priority, and its answer is read on the event loop thread,
// inside a call. Its own header says one thread owns a Detector and there is
// no lock inside it, so the lock has to be here: detect_lock_ covers the
// whole of consume() and tier two's step, and the loop thread takes it to
// build the detector, to set a threshold and to throw the detector away.
//
// A poll does not take it. After each decision the lane copies the track list
// and the front end's verdict into Published, and detections() and
// sourceStats read that under a lock held for a pointer copy. The copy is
// paid once per decision on the lane, which is signal identification's own
// thread and not the sample path, whether or not anyone polls.
//
// WHAT THIS SECTION USED TO SAY, under the heading "ONE LOCK AROUND THE WHOLE
// DETECTOR, AND WHY THAT IS THE CHEAP ANSWER": "The detector is written on
// the engine's completion thread, inside on_frame", that "the loop thread
// waits for at most one consume()", and that "a published snapshot copied per
// decision pays a copy on the sample path for every decision whether or not
// anyone polls". On 2026-09-23 the detector left the completion thread, and a
// loop thread waiting on a lock the below-normal lane holds would be waiting
// on the one thread a busy machine is allowed to leave waiting, so the
// snapshot that argument refused is what the polls now read.
//
// Nothing takes sink_lock_ while holding detect_lock_, which is what keeps
// ensure_detector's two locks from closing a cycle against stop().
//
// A DETECTOR FAILURE MUST NOT TAKE THE ENGINE DOWN
//
// The spectrum sink's Status is the engine's: core/engine/graph.cpp turns a
// failing sink into a failing dispatch, which ends the run. So a consume()
// that refuses a frame is recorded, detection is switched off, and the sink
// still returns success. The next detections call reports what happened. The
// only way consume() can refuse is a geometry that is not the one the
// detector was built against, which would mean two engines rather than one,
// and losing the track list is the right price for not losing the radio.
//
// THE RDS DECODERS LIVE HERE TOO, AND THE DETECTOR'S PRECEDENT IS ONLY HALF
// AN ARGUMENT FOR IT
//
// The half that carries: a decoder is host-side work on host-side PCM.
// core/decode/rds_bits.h takes a span of real samples and core/decode/
// rds_groups.h takes bits, neither has a shader behind it, and this server
// is already the thing a client asks. So the shape is the detector's: built
// on the first call rather than at startup, fed from a sink, one lock around
// the whole object because its own header says one thread owns it and there
// is no lock inside it. The sink copies the chunk onto a decode lane,
// core/rpc/decode_lane.h, and the decoder runs there.
//
// WHAT THE SENTENCE BEFORE THE LAST USED TO SAY: "run on the engine's
// completion thread inside a sink". Every decoder here moved to a decode lane
// on 2026-09-23; THE DECODE LANES, on the members, has why.
//
// The half that does not, and which had to be decided rather than
// inherited: the detector had nowhere else it could go. engine::Engine has
// no detector and no method returning tracks, and the spectrum sink it
// needs is the one this server already owns. RDS had somewhere else.
// core/engine could have grown a per-receiver decode stage, and
// core/engine/vrx.h says in as many words that it deliberately did not.
// Three reasons it stays out here:
//
//   1. Engine::attach_audio_sink is the composition point and it exists.
//      core/engine/vrx.h retracted its "optional decoder chain" sentence on
//      exactly these terms: a second decoder seam invented inside the
//      engine would mean the one written first gets deleted.
//   2. A decoder in the engine would have to hand its state back through an
//      Engine method, which means core/engine depending on core/decode and
//      an engine-level mirror of decode::StationState. The schema is
//      already that mirror and two of them would drift.
//   3. Nothing in the engine knows that a client asked. The whole saving
//      here is that a receiver nobody has asked about runs no decoder, and
//      "somebody asked" is a fact about a session.
//
// FIVE DIFFERENCES FROM THE DETECTOR THAT CHANGE THE CODE
//
// It is PER RECEIVER, so there is a map of these rather than one optional,
// and each one dies with the receiver it was built on rather than living as
// long as the Server.
//
// It ATTACHES rather than sets. The sink goes on through
// Engine::attach_audio_sink, so a recording, a loudspeaker or a
// subscribeAudio already on that receiver keeps its audio. The schema's own
// note on rdsStation said this call would have to be refused on a receiver
// that already had a sink, which was true when it was written and is not
// true now; the retraction is in core/rpc/revenant.capnp.
//
// It TOUCHES NOTHING BUT ITS OWN ROUTE on the sample path. AudioRoute needs
// an owner pointer because on_audio_chunk has to reach the server's node
// list and its fulfiller; an RdsRoute's sink call reads and writes that one
// route and nothing else, so a late call arriving after the Server is gone
// is safe as long as the route is, and the callable co-owns it. There is no
// gate on this one and that is why.
//
// It CANNOT FAIL THE DISPATCH either, and for a narrower reason than the
// detector's. The decoder has no refusal at all: RdsBitSync::process and
// RdsDecoder::feed both return void. What can go wrong is the chunk not
// being what the receiver promised, a rate or a channel count that is not
// what the decoder was built for, and that is recorded in the route and
// reported to the next poll rather than returned to the graph.
//
// And a client CAN tear this one down early, by removing the receiver,
// which the detector has no equivalent of. Every poll asks vrx_status
// first, so a receiver removed by any path, including one this session
// never saw, is answered in the engine's own words and its decoder is
// dropped there.
//
// WHAT IT COSTS, MEASURED RATHER THAN ASSERTED
//
// 12.07 ms of one core per second of composite at 171000 S/s, measured on
// 2026-09-20 by tests/rpc/test_rpc_rds.cpp's own timing case: a locked
// station through RdsBitSync::process with RdsDecoder::feed on its bit
// sink, one second timed out of the middle of the recording, best of three.
// That is 1.2 percent of one core, PER DECODING RECEIVER rather than per
// engine, so eight of them cost eight times it.
//
// The figure to compare against is the detector's 0.201 ms per frame above,
// which the same kind of run put at 0.7 percent of one core. Per chunk they
// land in the same place. A chunk at this project's 16384-sample blocks and
// a 1368000 S/s source is 2048 composite samples, so the decoder spends
// 0.145 ms on it against the detector's 0.201 ms on a frame.
//
// THE CPU SHARE WAS NOT THE NUMBER THAT MATTERED, and that is why the
// decoders moved. On the thread retiring GPU readbacks what a decoder really
// cost was latency added to every other sink behind it: 0.145 ms of work
// inside a 12 ms chunk interval, 1.2 percent of the budget before anything
// else on that thread had run, and eight decoders 1.2 ms of it. That was
// written as the point at which a decoder wants its own thread rather than
// the sink, and since 2026-09-23 every decoder has one: the sink copies the
// chunk to a decode lane and returns, so what a decoder costs the completion
// thread is the copy. docs/rpc.md, under Threading, has the measurement.
//
// WHAT THIS PARAGRAPH USED TO SAY: "THE CPU SHARE IS NOT THE NUMBER THAT
// MATTERS. This runs on the thread retiring GPU readbacks".
//
// AND IT COSTS MORE GPU THAN A LISTENING RECEIVER, NOT LESS
//
// docs/rpc.md carried "slightly LESS GPU than a listening receiver: the
// audio FIR runs at the output rate and needs 103 taps instead of 353", and
// the arithmetic in that same sentence disproves it. core/dsp/
// vrx_reference.cpp runs the audio decimation FIR at the OUTPUT rate, one
// detector evaluation per tap per output sample, and for a discriminator
// each of those is an atan2. So the count is output_rate * audio_taps:
//
//   listening   48000 x 353 = 16.9 M atan2/s
//   RDS        171000 x 103 = 17.6 M atan2/s
//
// Fewer taps, three and a half times the rate, and the product is 3.9
// percent higher. Four percent is still small and small was the point being
// made; "less" was the wrong word for it and is retracted here as well as
// there, because a reader sizing a device off this file should not have to
// find the doc to learn which way the inequality runs.

#include "core/rpc/server.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <capnp/message.h>
#include <capnp/rpc-twoparty.h>
#include <kj/async-io.h>
#include <kj/async.h>
#include <kj/exception.h>
#include <kj/memory.h>
#include <kj/string.h>

#include "core/capture/catalog.h"
#include "core/capture/decode_annotations.h"
#include "core/capture/search.h"
#include "core/capture/track_annotations.h"
#include "core/detect/detector.h"
#include "core/detect/front_end.h"
#include "core/detect/tier_two.h"
#include "core/engine/cpu_budget.h"
#include "core/engine/load_clock.h"
#include "core/engine/spsc_ring.h"
#include "core/engine/symbol_tap.h"
// P25 trunk following.
#include <chrono>
#include "core/decode/p25_trunk.h"
#include "core/engine/trunk_follower.h"
#include "core/plugin/engine_plugin.h"
#include "core/plugin/engine_plugin_abi.h"
#include "core/rpc/convert.h"
#include "core/rpc/decode_lane.h"
#include "core/rpc/decoders.h"
#include "core/rpc/listen.h"
#include "core/rpc/plugin_voice.h"
#include "core/rpc/signal_decoder_run.h"
#include "core/rpc/voice_audio.h"
#include "core/source/capabilities.h"
#include "core/source/registry.h"
#include "core/thread_role.h"
#include "core/transcribe/segmenter.h"
#include "core/transcribe/transcriber.h"

namespace revenant::rpc {
namespace {

// Engines that already have a server. See the header note above: the engine
// cannot be asked, so the answer is kept here.
//
// Function-local statics rather than namespace-scope objects, because
// Server::create is a library entry point and nothing stops a caller reaching
// it from another translation unit's static initialiser.
std::mutex& claim_lock() {
    static std::mutex lock;
    return lock;
}

std::vector<const engine::Engine*>& claimed_engines() {
    static std::vector<const engine::Engine*> engines;
    return engines;
}

[[nodiscard]] Status claim_engine(const engine::Engine& engine) {
    std::scoped_lock held(claim_lock());
    auto& engines = claimed_engines();
    if (std::ranges::find(engines, &engine) != engines.end()) {
        return fail("this engine already has an RPC server. A second one would replace the "
                    "first's spectrum sink, and the first would then hold subscriptions that "
                    "never receive another frame");
    }
    engines.push_back(&engine);
    return {};
}

void release_engine(const engine::Engine& engine) {
    std::scoped_lock held(claim_lock());
    std::erase(claimed_engines(), &engine);
}

// The four-value type Cap'n Proto carries, from the category we hold.
//
// THREE OF OUR SIX MAP AND THREE DO NOT, and the reason is the protocol rather
// than this function. capnp::rpc::Exception is a reason, a type and a trace;
// there is no detail blob on the wire, so nothing can be smuggled beside the
// type. Unreachable and Unauthenticated never arise on this side of a
// connection that exists, so their absence costs nothing: a client generates
// both locally, at the point where it failed to reach or failed to log in.
// Unclassified is the honest answer for everything else, which is what FAILED
// already means in rpc.capnp's own words: repeating the operation without a
// change in the state of the world would fail again.
//
// So a refusal a client has to ACT on does not belong here. rpc.capnp says it
// under its own Exception struct: exceptions should not be used to flag
// conditions a client is expected to handle in an application-specific way.
// Those are result fields in revenant.capnp.
[[nodiscard]] kj::Exception::Type to_exception_type(ErrorCategory category) {
    switch (category) {
        case ErrorCategory::Disconnected:
            return kj::Exception::Type::DISCONNECTED;
        case ErrorCategory::Overloaded:
            return kj::Exception::Type::OVERLOADED;
        case ErrorCategory::Unimplemented:
            return kj::Exception::Type::UNIMPLEMENTED;
        case ErrorCategory::Unreachable:
        case ErrorCategory::Unauthenticated:
        case ErrorCategory::TimedOut:
        case ErrorCategory::Unclassified:
            break;
    }
    return kj::Exception::Type::FAILED;
}

// An engine failure becomes a Cap'n Proto exception carrying the engine's own
// message. Defaulting the result instead would hand a client a zeroed struct
// and no way to tell it from a real answer.
//
// WHAT THIS FUNCTION USED TO DO: every error became
// kj::Exception::Type::FAILED, whatever it was. An engine that was out of
// device memory and an engine that had been handed a frequency out of range
// were the same verdict to a client, so a client could not schedule a retry
// differently from a correction it would never make. The type now comes from
// Error::category, and error.h says what that carries and what it does not.
[[nodiscard]] kj::Exception to_exception(const Error& error) {
    // error.h: a zero code means the failure was ours rather than a call's, so
    // printing it would attribute our own message to a driver.
    const std::string text = error.code == 0
                                 ? error.message
                                 : std::format("{} (code {})", error.message, error.code);
    return {to_exception_type(error.category), __FILE__, __LINE__,
            kj::heapString(text.data(), text.size())};
}

// The schema's CaptureQuery as search.h's. The schema's defaults are the
// extremes of the range, and an extreme reads back as no filter at all, so
// a query the client left alone is the same query as one it never sent.
[[nodiscard]] capture::Query read_capture_query(schema::CaptureQuery::Reader in) {
    constexpr std::int64_t lowest = std::numeric_limits<std::int64_t>::min();
    constexpr std::int64_t highest = std::numeric_limits<std::int64_t>::max();
    capture::Query out;
    if (in.getFromNs() != lowest) {
        out.from_ns = in.getFromNs();
    }
    if (in.getToNs() != highest) {
        out.to_ns = in.getToNs();
    }
    if (in.getFreqLow() != lowest) {
        out.freq_low = in.getFreqLow();
    }
    if (in.getFreqHigh() != highest) {
        out.freq_high = in.getFreqHigh();
    }
    out.min_confidence = in.getMinConfidence();
    if (in.getHasMinSnr()) {
        out.min_snr_db = in.getMinSnrDb();
    }
    out.min_duration_ns = in.getMinDurationNs();
    out.family = std::string(in.getFamily().cStr());
    out.generator = std::string(in.getGenerator().cStr());
    out.decoder = std::string(in.getDecoder().cStr());
    for (const auto term : in.getDecoded()) {
        out.decoded.emplace_back(term.getKey().cStr(), term.getValue().cStr());
    }
    return out;
}

// How long a decoded identifier may go unheard before its span closes. Long
// enough to ride over a P25 control channel's gaps between TSBKs naming the
// same talkgroup, short enough that two calls a minute apart are two hits.
constexpr double kDecodeAnnotationGapSeconds = 10.0;

// Where wideband routes number from. A route on a wideband tap has no
// receiver, but every DecodedMessage and image event carries a vrx and the
// decode route map is keyed on one, so it takes a number of its own from a
// range no receiver reaches: receiver ids count up from one and the engine
// would have to make four billion of them first.
constexpr std::uint32_t kWidebandRouteBase = 0xF000'0000U;

// A receiver's granted passband in absolute hertz, place_tap's arithmetic.
[[nodiscard]] std::pair<double, double> decoded_passband(const engine::EngineInfo& info,
                                                         const engine::VrxStatus& status) {
    const double center = static_cast<double>(info.source_center) +
                          static_cast<double>(status.params.center);
    return {center + static_cast<double>(status.placement.granted_low),
            center + static_cast<double>(status.placement.granted_high)};
}

// A decoded field as the text a capture annotation stores and a search
// compares: integers in decimal, so "mmsi=366123456" matches what AIS sent.
[[nodiscard]] std::string decoded_text(const DecodedField& field) {
    if (const auto* value = field.integer()) {
        return std::to_string(*value);
    }
    if (const auto* value = field.real()) {
        return std::format("{}", *value);
    }
    if (const auto* value = field.flag()) {
        return *value ? "true" : "false";
    }
    if (const auto* value = field.text()) {
        return *value;
    }
    if (const auto* value = field.bytes()) {
        std::string hex;
        hex.reserve(value->size() * 2);
        for (const std::uint8_t byte : *value) {
            hex += std::format("{:02x}", byte);
        }
        return hex;
    }
    return {};
}

void write_capture_catalog(schema::CaptureCatalog::Builder out, const CaptureCatalog& in) {
    auto segments = out.initSegments(static_cast<unsigned>(in.segments.size()));
    for (std::size_t i = 0; i < in.segments.size(); ++i) {
        const CaptureSegment& from = in.segments[i];
        auto row = segments[static_cast<unsigned>(i)];
        row.setStartNs(from.start_ns);
        row.setDurationNs(from.duration_ns);
        row.setCenter(from.center_hz);
        row.setSampleRate(from.sample_rate);
        row.setFormat(from.format.c_str());
        row.setBytes(from.bytes);
        row.setCloseReason(from.close_reason.c_str());
        row.setAnnotations(from.annotations);
        row.setStreamEpoch(from.stream_epoch);
        row.setFirstIndex(from.first_index);
        row.setSampleCount(from.sample_count);
    }
    auto gaps = out.initGaps(static_cast<unsigned>(in.gaps.size()));
    for (std::size_t i = 0; i < in.gaps.size(); ++i) {
        auto row = gaps[static_cast<unsigned>(i)];
        row.setStreamEpoch(in.gaps[i].stream_epoch);
        row.setFromNs(in.gaps[i].from_ns);
        row.setToNs(in.gaps[i].to_ns);
        row.setSamples(in.gaps[i].samples);
    }
    out.setCapturedNs(in.captured_ns);
    out.setBytes(in.bytes);
    out.setRootBytes(in.root_bytes);
    out.setInProgress(in.in_progress);
    out.setOrphaned(in.orphaned);
    auto problems = out.initProblems(static_cast<unsigned>(in.problems.size()));
    for (std::size_t i = 0; i < in.problems.size(); ++i) {
        problems.set(static_cast<unsigned>(i), in.problems[i].c_str());
    }
}

void write_capture_search(schema::CaptureSearchResult::Builder out,
                          const CaptureSearchResult& in) {
    auto hits = out.initHits(static_cast<unsigned>(in.hits.size()));
    for (std::size_t i = 0; i < in.hits.size(); ++i) {
        const CaptureHit& from = in.hits[i];
        auto row = hits[static_cast<unsigned>(i)];
        row.setStartNs(from.start_ns);
        row.setEndNs(from.end_ns);
        row.setFreqLower(from.freq_lower_hz);
        row.setFreqUpper(from.freq_upper_hz);
        row.setConfidence(from.confidence);
        row.setSnrDb(from.snr_db);
        row.setPeakDb(from.peak_db);
        row.setFamily(from.family.c_str());
        row.setGenerator(from.generator.c_str());
        row.setTrackId(from.track_id);
        row.setReplayUri(from.replay_uri.c_str());
        row.setDecoder(from.decoder.c_str());
        auto decoded = row.initDecoded(static_cast<unsigned>(from.decoded.size()));
        for (std::size_t j = 0; j < from.decoded.size(); ++j) {
            decoded[static_cast<unsigned>(j)].setKey(from.decoded[j].first.c_str());
            decoded[static_cast<unsigned>(j)].setValue(from.decoded[j].second.c_str());
        }
    }
    out.setMatched(in.matched);
    auto skipped = out.initSkipped(static_cast<unsigned>(in.skipped.size()));
    for (std::size_t i = 0; i < in.skipped.size(); ++i) {
        skipped.set(static_cast<unsigned>(i), in.skipped[i].c_str());
    }
}

[[nodiscard]] std::string describe(const kj::Exception& exception) {
    const kj::StringPtr text = exception.getDescription();
    return {text.cStr(), text.size()};
}

// The schema carries a receiver id as UInt64 and engine::VrxId holds 32 bits.
// A value that does not fit cannot name a receiver this engine issued, and
// truncating it would address a different one.
[[nodiscard]] Expected<engine::VrxId> to_vrx_id(std::uint64_t wire) {
    if (wire > std::numeric_limits<std::uint32_t>::max()) {
        return fail(std::format("no receiver {} is registered", wire));
    }
    return engine::VrxId{static_cast<std::uint32_t>(wire)};
}

// A frame that owns its bins, so it can outlive the sink call.
//
// engine::SpectrumFrame is reused verbatim rather than mirrored, because
// convert.cpp's write_spectrum_frame takes one and this file is not allowed to
// write its own conversion.
//
// Filled in place rather than constructed per frame. See the note at the top:
// the copy has to happen, the allocation behind it does not, and the thread
// doing both is the one retiring GPU readbacks.
class FrameCopy {
public:
    FrameCopy() = default;

    FrameCopy(const FrameCopy&) = delete;
    FrameCopy& operator=(const FrameCopy&) = delete;

    // assign rather than a fresh vector: it keeps whatever capacity this
    // buffer already had, so a recycled one copies the bins without reaching
    // the allocator at all.
    void assign(const engine::SpectrumFrame& source) {
        bins_.assign(source.power_db.begin(), source.power_db.end());
        frame_ = source;
        frame_.power_db = std::span<const float>(bins_);
    }

    [[nodiscard]] const engine::SpectrumFrame& frame() const { return frame_; }

private:
    std::vector<float> bins_;
    engine::SpectrumFrame frame_;
};

// The same for one receiver's passband. A separate class and not a template
// over the two frame types, because the two structs share no base and the
// saving would be one small copy each.
class PassbandCopy {
public:
    PassbandCopy() = default;

    PassbandCopy(const PassbandCopy&) = delete;
    PassbandCopy& operator=(const PassbandCopy&) = delete;

    void assign(const engine::PassbandFrame& source) {
        bins_.assign(source.power_db.begin(), source.power_db.end());
        raw_.assign(source.raw_power_db.begin(), source.raw_power_db.end());
        marks_.assign(source.notch_marks.begin(), source.notch_marks.end());
        carriers_.assign(source.carriers.begin(), source.carriers.end());
        audio_.assign(source.audio_power_db.begin(), source.audio_power_db.end());
        ticks_.assign(source.audio_notch_hz.begin(), source.audio_notch_hz.end());
        frame_ = source;
        frame_.power_db = std::span<const float>(bins_);
        frame_.raw_power_db = std::span<const float>(raw_);
        frame_.notch_marks = std::span<const engine::PassbandNotchMark>(marks_);
        frame_.carriers = std::span<const engine::PassbandCarrier>(carriers_);
        frame_.audio_power_db = std::span<const float>(audio_);
        frame_.audio_notch_hz = std::span<const double>(ticks_);
        // Constellation and eye panel (#17): copied by value, the tap's
        // own scope is rewritten on the next frame.
        if (source.symbols != nullptr) {
            symbols_ = *source.symbols;
            frame_.symbols = &symbols_;
        } else {
            frame_.symbols = nullptr;
        }
    }

    [[nodiscard]] const engine::PassbandFrame& frame() const { return frame_; }

private:
    std::vector<float> bins_;
    std::vector<float> raw_;
    std::vector<engine::PassbandNotchMark> marks_;
    std::vector<engine::PassbandCarrier> carriers_;
    std::vector<float> audio_;
    std::vector<double> ticks_;
    engine::SymbolScope symbols_;  // #17
    engine::PassbandFrame frame_;
};

// The most frame buffers that can exist at once, and so the pool's capacity:
// one being filled on the completion thread, one waiting in the slot, one
// being fanned out on the loop thread. core/engine/scheduler.h has exactly
// one completion thread, so no two frames are ever mid-copy.
constexpr std::size_t kFrameBuffers = 3;

// What listSources answers with, and how the worker thread hands one back.
using SourceListing = std::vector<source::SourceCapabilities>;
using ListingFulfiller = kj::Own<kj::CrossThreadPromiseFulfiller<SourceListing>>;

// The bounds this file checks a threshold against before it reaches the
// detector, which checks its own as well.
//
// Duplicated on purpose and duplicated NARROWER. Detector::set_thresholds
// accepts -200 to 200 dB, which are the bounds of the arithmetic rather than
// of anything an operator means; tools/cli/main.cpp refuses outside -60 to
// 120 on the command line and this is the same interval said to a GUI. The
// wider check downstream still runs, so a value this accepts and the detector
// refuses is a mistake in this file rather than a client's, and the message
// will say so.
constexpr double kMinDetectionThresholdDb = -60.0;
constexpr double kMaxDetectionThresholdDb = 120.0;

// How long one call asking for listenForSpeech keeps the watch on: many polls
// of a client that is still there, and a few looks for one that went away.
constexpr std::uint64_t kSpeechWatchNs = 10'000'000'000;

// What one detections call takes off the detector, on the loop thread, under
// detect_lock_.
//
// The tracks are copied rather than spanned. Detector::tracks() is valid only
// until the next consume(), which the sigid lane may reach the instant the
// lock is released, and the capnp message is written after that. The lane
// takes this copy itself after each decision, and a detections call reads it.
struct DetectionSnapshot {
    std::vector<detect::Track> tracks;
    std::uint64_t decisions = 0;
    std::uint64_t last_decision = 0;
    std::uint32_t total = 0;
    double threshold_db = 0.0;

    // Seconds of source time a track survives with no evidence, which a
    // display has to have and cannot derive: it is the detector's
    // configuration and the wire is the only place a client can read it.
    double hold_seconds = 0.0;

    // The detector's noise floor across the span, the median over bins of
    // the floor it estimated under this decision, in dBFS. Zero until it has
    // decided. See DetectionList.noiseFloorDbfs.
    double noise_floor_dbfs = 0.0;
};

// The median over bins of a per-bin linear floor, in dB. The median rather
// than the mean because the floor under a strong station is pulled up by its
// skirts over a few knots, and one such station should not move the figure
// for a whole span of empty bins.
[[nodiscard]] double span_noise_floor_db(std::span<const double> floor) {
    if (floor.empty()) {
        return 0.0;
    }
    std::vector<double> sorted(floor.begin(), floor.end());
    const auto middle = sorted.begin() + static_cast<std::ptrdiff_t>(sorted.size() / 2);
    std::nth_element(sorted.begin(), middle, sorted.end());
    const double linear = *middle;
    return linear > 0.0 ? 10.0 * std::log10(linear) : 0.0;
}

// One subscriber. Touched only on the event loop thread, so none of it is
// atomic and none of it is locked.
//
// enable_shared_from_this because a send's continuation has to find this node
// again later and must tolerate it having been dropped in the meantime: the
// client may cancel, or disconnect, while a frame is still on the wire.
struct Subscription : std::enable_shared_from_this<Subscription> {
    Subscription(schema::SpectrumReceiver::Client client, std::uint32_t nth)
        : receiver(kj::mv(client)), every_nth(nth) {}

    schema::SpectrumReceiver::Client receiver;
    std::uint32_t every_nth = 1;

    // The whole of the backpressure rule: true from the moment a frame is
    // handed to this receiver until its call resolves. A frame arriving while
    // it is true is dropped and counted.
    bool in_flight = false;

    bool cancelled = false;
};

// The audio depth clamp, in milliseconds. Zero asks for the default.
//
// The ceiling is the schema's. The floor is 20 ms, which is under one chunk
// on every source this tree has run and is therefore not the binding
// constraint; the binding one is the two-chunk floor applied in frames when
// the first chunk arrives. It is here so that a client asking for 1 ms is
// told the number changed rather than being handed its own value back and a
// queue that behaves like something else.
constexpr std::uint32_t kDefaultAudioBufferMillis = 500;
constexpr std::uint32_t kMinAudioBufferMillis = 20;
constexpr std::uint32_t kMaxAudioBufferMillis = 5000;

// Chunk buffers a subscription keeps for reuse. Small on purpose: the queue
// itself is the buffer, and this is only what keeps the engine's completion
// thread out of the allocator in the steady state, where at most one buffer
// is being refilled while another is on its way out.
constexpr std::size_t kAudioSpareBuffers = 4;

[[nodiscard]] constexpr std::uint32_t grant_audio_buffer_millis(std::uint32_t asked) {
    const std::uint32_t wanted = asked == 0 ? kDefaultAudioBufferMillis : asked;
    return std::clamp(wanted, kMinAudioBufferMillis, kMaxAudioBufferMillis);
}

// One chunk, owning its samples so it can outlive the sink call.
//
// engine::AudioChunk::samples is valid for the duration of that call and not
// after, exactly like a spectrum frame's bins, and audio is queued rather
// than replaced, so the copy is what makes the queue legal at all.
struct AudioChunkBuffer {
    std::vector<float> samples;
    std::uint64_t sample_index = 0;
    std::uint32_t frames = 0;
    std::uint32_t rate = 0;
    std::uint16_t channels = 1;
    bool squelch_open = true;
};

// One subscriber to one receiver's audio.
//
// UNLIKE EVERY OTHER NODE IN THIS FILE, PART OF THIS ONE IS SHARED. The
// display subscriptions keep a single frame in a slot and are touched only
// on the loop thread. Audio is a queue, because a chunk is the only copy of
// that instant and the newest is worth no more than the one before it, and
// the thread the audio arrives on has to be able to push into that queue
// without waiting for the loop: the engine's completion thread for a
// receiver's own audio, a decode lane for a P25 receiver's voice. So
// everything under `lock` is written by both threads and everything above it
// is the loop thread's alone.
class ServerImpl;

// One receiver being transcribed: its segmenter, and where the receiver was.
//
// SPEECH TO TEXT HANGS OFF THE AUDIO ROUTE, not a sink of its own, so a
// digital voice receiver is decoded once whether somebody is listening, being
// transcribed, or both: a P25 decoder and a plugin vocoder handle per receiver,
// not two. A voice route feeds this on its decode lane straight after it
// queues the listener's chunk; an analogue route, whose own work stays on the
// engine's completion thread, posts the chunk to a decode lane and the
// segmenting runs there. Either way the completion thread only copies.
//
// Co-owned by the lane work that feeds it, so `owner` is cleared under `lock`
// when it is taken off or the server stops and a late chunk finds null.
struct TranscriptTap {
    TranscriptTap(engine::VrxId which, transcribe::SegmentBy how, std::string_view demod)
        : vrx(which), by(how), mode(demod), segmenter(transcribe::segmenter_config_for(how)) {}

    const engine::VrxId vrx;
    const transcribe::SegmentBy by;
    const std::string mode;

    std::mutex lock;
    ServerImpl* owner = nullptr;
    transcribe::Segmenter segmenter;
    std::vector<transcribe::Utterance> closed;

    // Where the receiver is, absolute hertz, and the source rate that places a
    // chunk on the source clock. Written by the loop thread on every
    // reconcile, so a retune is picked up within one; an utterance carries
    // what was here when it closed. The segmenter never lets an utterance
    // span two tunings, so the error is bounded by one reconcile period after
    // a retune.
    std::int64_t center_hz = 0;
    std::int64_t low_hz = 0;
    std::int64_t high_hz = 0;
    double source_rate = 0.0;

    // What a P25 call said about itself, kept from the last voiced chunk so
    // the utterance closing after the terminator still carries it.
    std::vector<transcribe::CallField> fields;
};

struct AudioNode : std::enable_shared_from_this<AudioNode> {
    AudioNode(schema::AudioReceiver::Client client, engine::VrxId which,
              std::uint32_t millis)
        : receiver(kj::mv(client)), vrx(which), granted_millis(millis) {}

    // Set here and never written again, which is what makes it legal for
    // on_audio_chunk to read them on the thread the audio arrives on. They
    // were both filed under "Loop thread only" below until 2026-09-20, and
    // granted_millis is read by that other thread on every chunk: a label
    // saying a field belongs to one thread while another reads it is worse
    // than no label, because the next person to add a field copies the
    // neighbour that looks closest.
    //
    // The node is constructed and only then handed to add_audio, so the
    // thread the audio arrives on cannot see either of these before the
    // constructor has finished with them.
    const engine::VrxId vrx;
    const std::uint32_t granted_millis = 0;

    // Loop thread only.
    schema::AudioReceiver::Client receiver;
    bool in_flight = false;
    bool cancelled = false;
    bool ended_sent = false;

    // Both threads, under `lock`.
    std::mutex lock;
    std::deque<AudioChunkBuffer> queue;
    std::vector<AudioChunkBuffer> spare;

    // The depth in force, and zero until the first chunk sets it. See the
    // schema's note on AudioStats::bufferFrames for why it cannot be
    // computed when the subscription is answered.
    std::uint64_t buffer_frames = 0;
    std::uint64_t queued_frames = 0;

    // Evicted since the last chunk this node was sent, which is exactly what
    // rides out on the next one as framesDroppedBefore.
    std::uint64_t dropped_before = 0;

    std::uint64_t frames_sent = 0;
    std::uint64_t frames_dropped = 0;
    std::uint64_t drop_events = 0;

    // True while the queue is evicting, so drop_events counts the edge
    // rather than the frames.
    bool dropping = false;
};

class ServerImpl;

// Everything one receiver's audio sink needs, co-owned by the sink callable.
//
// The same shape as SinkGate below and for the same reason: the callable
// outlives the Server whenever a dispatch was in flight when the sink came
// off, so `owner` is cleared under this lock and a late call finds null
// instead of freed memory. It carries the node list as well, because the
// thread the sink's work runs on is the one that has to walk it: the
// completion thread for a receiver's own audio, a decode lane for a P25
// receiver's voice.
struct AudioRoute {
    std::mutex lock;
    ServerImpl* owner = nullptr;
    std::vector<std::shared_ptr<AudioNode>> nodes;
    engine::AudioSinkId sink = 0;

    // The decode lane a voice route runs on, null for a receiver's own
    // audio, which stays on the completion thread. Set before the sink goes
    // on and never written again.
    std::shared_ptr<DecodeLane> lane;

    // A p25p1 receiver's route carries its voice rather than its output. Set
    // when the route is made and never written again, so the sink's work
    // reads it like everything else here without it ever changing under a
    // chunk. See core/rpc/voice_audio.h.
    bool p25_voice = false;

    // A dstar or dmr receiver's route carries its voice through a vocoder
    // plugin, on the same terms as p25_voice. core/rpc/plugin_voice.h.
    std::optional<PluginVoiceMode> plugin_voice;

    // Either kind of voice route.
    [[nodiscard]] bool carries_voice() const { return p25_voice || plugin_voice.has_value(); }

    // Everything below is the voice route's, under `lock`. The stream is
    // built on the first chunk at that chunk's rate, on DecodeRoute's
    // argument that the rate a complex path delivers is the chunk's.
    std::unique_ptr<P25AudioStream> voice;
    std::unique_ptr<PluginVoiceStream> plugin_stream;
    VoiceChunk voice_out;

    // A signal decoder on this receiver, whose audio stands in for the
    // receiver's own while it has any. Under `lock`; null on a voice route.
    // The server's map or its retiring list always holds it too, so the last
    // reference, whose release waits for the plugin, is never this one.
    std::shared_ptr<SignalDecoderRun> signal;
    std::vector<float> signal_out;

    // The retune fence, on exactly RdsRoute::epoch_target's terms. A chunk
    // below the target goes out as silence rather than being decoded.
    std::uint64_t epoch_target = 0;
    std::uint64_t epoch_reached = 0;
    [[nodiscard]] bool discarding() const { return epoch_reached < epoch_target; }

    // Why the voice stream stopped, empty while it has not. Terminal, on
    // RdsRoute::fault's argument, and turned into ended() on the loop thread
    // because the decode lane the stream runs on must not touch a
    // capability.
    std::string fault;
    bool fault_reported = false;

    // Speech to text on this receiver, null when it is not being transcribed.
    // A route lives while it has a subscriber OR a tap. For an analogue
    // route the chunk goes to tap_lane with tap_work; a voice route feeds the
    // tap directly on the lane it already runs on. All three under `lock`.
    std::shared_ptr<TranscriptTap> tap;
    std::shared_ptr<DecodeLane> tap_lane;
    std::shared_ptr<const LaneWork> tap_work;
};

// One subscriber to every transcript. Loop thread only: transcripts reach the
// loop through transcript_pending_ and are queued here by drain_transcripts.
struct TranscriptNode : std::enable_shared_from_this<TranscriptNode> {
    explicit TranscriptNode(schema::TranscriptReceiver::Client client)
        : receiver(kj::mv(client)) {}

    schema::TranscriptReceiver::Client receiver;
    bool in_flight = false;
    bool cancelled = false;
    bool ended_sent = false;
    std::deque<transcribe::Transcript> queue;
    std::uint64_t dropped_before = 0;
};

// A transcript subscription's queue, in transcripts. A transcript is a few
// hundred bytes and arrives seconds apart per receiver, so this is minutes of
// a busy band held for a client that stalled.
constexpr std::size_t kTranscriptQueueDepth = 256;

// The most transcripts held between the recogniser's thread and the loop.
constexpr std::size_t kTranscriptPendingDepth = 256;

// How often the loop reconciles the receivers being transcribed against the
// engine's: new receivers taken in, removed ones let go, a retune's new
// frequency picked up, the model becoming ready acted on.
constexpr std::uint64_t kTranscriptReconcileNs = 500'000'000;

// ---------------------------------------------------------------------------
// RDS
// ---------------------------------------------------------------------------

// The top of the FM composite: the 57 kHz subcarrier plus the 2375 Hz of
// clause 1.7 shaping. Both the passband condition and the audio rate
// condition below are this number in different units.
constexpr dsp::Hertz kCompositeTopHz = 59'375;

// The audio rate a composite from a RECEIVER has to clear, as opposed to one
// from a file or a modulator.
//
// core/decode/rds_bits.h enforces decode::kMinimumRateHz, which is 125000,
// and says at length why it is not this number: a composite that went
// through no audio filter is intact at 125000 and refusing it would be the
// decoder declining a signal because of a stage that was not in the path. A
// composite from a receiver did go through one. dsp::design_audio_taps puts
// the decimation filter's passband edge at 0.4 of the audio rate, so 59375
// is inside the passband only from 59375/0.4 up, and this is that quotient
// rounded up to the hertz.
//
// It applies only when the decimation resolved above one. At a decimation of
// one the planner designs no audio filter at all and the decoder's own 125000
// is the true bound, which is why the refusal below distinguishes the two
// rather than quoting one number.
constexpr dsp::SampleRate kFilteredCompositeRateHz = 148'438;

// What one rdsStation call takes off a decoder, on the loop thread, under
// that route's lock.
//
// The station state is COPIED rather than referenced, for the reason
// DetectionSnapshot copies tracks: the decode lane may be inside the decoder
// the instant the lock is released, and the capnp message is written after
// that. The copy allocates, on the AF, ODA and EON vectors, and the lane
// waits for it. The vectors are bounded at 16 EON entries and a handful of
// frequencies, so the wait is short and it is the lane's rather than the
// thread retiring GPU readbacks.
struct RdsSnapshot {
    decode::StationState state;
    decode::RdsBitsStatus bits;
    decode::Region region = decode::Region::kRds;

    // The block layer's counters, which are nine accessors on RdsDecoder
    // rather than a struct it hands out.
    decode::SyncState sync = decode::SyncState::kHunting;
    std::uint64_t bits_fed = 0;
    std::uint64_t groups_decoded = 0;
    std::uint64_t blocks_good = 0;
    std::uint64_t blocks_corrected = 0;
    std::uint64_t blocks_dropped = 0;
    std::uint64_t sync_acquisitions = 0;
    std::uint64_t sync_losses = 0;

    // The server's own six.
    std::uint32_t composite_rate = 0;
    std::uint64_t last_group_sample = 0;
    std::uint64_t ta_changed_at = 0;

    // The retune fence, as a state and a size. See RdsRoute::epoch_target.
    bool discarding = false;
    std::uint64_t chunks_discarded = 0;

    // Empty while the decoder is running. See RdsRoute::fault, and
    // rds_station for why a faulted decoder answers rather than refusing.
    std::string fault;
};

// One receiver's RDS decode.
//
// THE SINK CALLABLE CO-OWNS THIS AND REACHES NOTHING ELSE. See the note at
// the top of the file: unlike AudioRoute there is no owner pointer and no
// gate, because the decode lane's whole job here is to push samples into
// the two objects below and update three indices beside them.
struct RdsRoute {
    RdsRoute(engine::VrxId which, std::uint32_t rate, decode::Region what,
             decode::RdsBitSync sync)
        : vrx(which), composite_rate(rate), region(what), bits(std::move(sync)),
          groups(what) {}

    // Set before the route is handed to its decode lane and never written
    // again, so reading them there needs no lock.
    const engine::VrxId vrx;
    const std::uint32_t composite_rate;

    // Whether `vrx` is a companion this server made, rather than the
    // receiver the station is asked for. A WFM receiver playing stereo runs
    // below the composite rate, so its RDS comes from a second receiver on
    // the same tuning at the composite rate, opened by open_rds and removed
    // with the route. The route is keyed in rds_routes_ by the listener's
    // receiver either way. Set before the route is shared and never written
    // again.
    bool companion = false;

    // Loop thread only: the token that detaches the sink again, and the
    // decode lane the decode runs on.
    engine::AudioSinkId sink = 0;
    std::shared_ptr<DecodeLane> lane;

    // Everything below is written by the decode lane and read by the loop
    // thread, under this lock. setRdsRegion writes all of it from the
    // loop thread instead, which is the one place the ownership reverses and
    // is why the region is in here rather than beside composite_rate.
    std::mutex lock;

    decode::Region region;
    decode::RdsBitSync bits;
    decode::RdsDecoder groups;

    std::uint64_t last_group_sample = 0;

    // THE RETUNE FENCE. Engine::set_vrx_params only QUEUES a control op, so
    // reset_rds_for_vrx clearing this decoder on the loop thread leaves the
    // frames already recorded at the old tuning still on their way to the
    // sink. Without a fence they land in the decoder that was just cleared,
    // which reads as the NEW station's first samples and is worse than not
    // clearing at all.
    //
    // TWO READINGS OF ONE NUMBER, WHICH IS THE WHOLE ARRANGEMENT.
    // epoch_target is VrxStatus::tuning_epoch read on the loop thread after
    // the retune was queued: the epoch this receiver's chunks will carry
    // once the graph has applied everything asked of it. epoch_reached is
    // the highest AudioChunk::tuning_epoch the sample path has delivered. A
    // chunk below the target is the tuning the client just left, so it is
    // discarded; a chunk at or above it is the tuning the client asked for.
    //
    // It cannot stick. The graph moves the applied epoch for every retune
    // op, including one the stage refuses, and it never queues an op
    // without also moving the number vrx_status reports, so every target
    // this route can hold is one some chunk will carry. A target set for a
    // receiver that then stops producing chunks is not a stuck fence: there
    // is nothing to decode either way.
    //
    // WHAT THIS USED TO BE, BECAUSE IT FAILED SILENTLY AND PERMANENTLY.
    // Until this change the loop thread counted resets into retunes_pending
    // and the sample path took one off per OBSERVED CHANGE of chunk epoch.
    // Graph::drain_control applies the whole queued stack in one pass
    // before a single frame is recorded, so two retunes for one receiver
    // inside one block period take the epoch from 0 to 2 and produce ONE
    // stamped change. The count went to two, came down to one, and stayed
    // there: every later chunk was discarded, bits.process was never
    // reached again, and rdsStation answered with zeros and no fault, which
    // on the wire is indistinguishable from a receiver pointed at a quiet
    // channel. A dial drag reaches it, and so does any client that sets
    // centre and bandwidth in two calls. The same count was also lost
    // whenever an epoch landed only on a frame that produced no samples,
    // because such a frame is never delivered and its change never
    // observed. Comparing against a target has neither failure: it does not
    // care how many retunes share a drain, or whether any particular epoch
    // was ever carried by a chunk.
    //
    // A RETUNE BEFORE THE FIRST CHUNK IS NOW FENCED TOO, which the counting
    // version could not do and said so. There is no "first epoch" to
    // establish: the target is read off the receiver rather than inferred
    // from what has been seen, so a reset arriving before any chunk fences
    // exactly like one arriving after.
    std::uint64_t epoch_target = 0;
    std::uint64_t epoch_reached = 0;

    // Chunks the fence threw away, cumulative for the life of this decoder.
    //
    // ON THE WIRE, and that is the point of it rather than a diagnostic
    // afterthought. A decoder that is discarding looks exactly like a
    // decoder hearing nothing: same zeros, same empty fault, same frozen
    // counters. Reporting the state and its size is what lets a client say
    // which, and it is what would have made the counting bug above a
    // question somebody asked on the first poll instead of a quiet band
    // nobody doubted.
    std::uint64_t chunks_discarded = 0;

    // Whether the fence is up right now: the sample path has not yet
    // delivered a chunk from the tuning the client last asked for.
    [[nodiscard]] bool discarding() const { return epoch_reached < epoch_target; }

    // The index at which ta last CHANGED, which is not the index at which it
    // was first received. The first valid value is the state the station was
    // already in when this decoder started, and recording it here would tell
    // a client an announcement boundary happened where none did. So a
    // station tuned mid-announcement reads ta true with this at zero, which
    // is the honest answer.
    std::uint64_t ta_changed_at = 0;
    bool ta_seen = false;
    bool last_ta = false;

    // Why this decoder stopped, empty while it has not. The sink must not
    // fail the dispatch, so a chunk that is not what the receiver promised
    // is recorded here and reported to the next caller. Same arrangement as
    // detector_fault_ and for the same reason.
    //
    // TERMINAL, AND THAT IS CORRECT RATHER THAN UNFINISHED. The only two
    // ways to set it are a channel count and a rate that are not what the
    // decoder was built for, both of which are SHAPE, and
    // Graph::set_vrx_params refuses a retune that changes the shape rather
    // than applying it. So a receiver that delivered the wrong thing once
    // has no way to start delivering the right one, and a recovery path
    // would be a way to ask the same broken receiver again. Removing the
    // receiver and adding another is the recovery, and it is the only one
    // that changes anything.
    //
    // Neither reset clears it. set_rds_region does not, because a region is
    // not a shape; reset_rds_for_vrx does not, for the same reason. Both say
    // so where they do it.
    //
    // ON THE WIRE as RdsStation::fault since 2026-09-20, so a client can
    // tell a decoder that stopped from a receiver that went without matching
    // prose. rds_station has why that is a field rather than a refusal.
    std::string fault;
};

// ---------------------------------------------------------------------------
// Decoded messages
// ---------------------------------------------------------------------------

// How many messages one subscription holds before it evicts the oldest.
//
// A message is the only copy of an event, so a subscription queues, which is
// audio's rule rather than the display streams'. The depth is a count rather
// than a duration because a decoder's message rate is the transmitter's and
// not the engine's: P25 produces a data unit every 180 ms during a call and
// nothing between calls. 256 is 46 seconds of back-to-back P25 voice frames,
// which is far longer than any client stall this is meant to absorb, and at a
// few hundred bytes a message it is well under a megabyte a subscription.
constexpr std::size_t kDecodedQueueDepth = 256;

// Image events a subscription may hold, rows mostly. Far deeper than the
// message queue because an image is hundreds of rows produced in a burst, and
// evicting one is a visible hole. 4096 rows of 640 RGB pixels is 7.5 MiB.
constexpr std::size_t kDecodedImageQueueDepth = 4096;

// One subscriber to one decoder on one receiver.
//
// Split the way AudioNode is: the loop thread alone touches the capability and
// the flight flags, and the queue under `lock` is written by the completion
// thread and drained by the loop.
struct DecodedNode : std::enable_shared_from_this<DecodedNode> {
    DecodedNode(schema::DecodedReceiver::Client client, engine::VrxId which,
                std::string_view name)
        : vrx(which), decoder(name), receiver(kj::mv(client)) {}

    // Set here and never written again.
    const engine::VrxId vrx;
    const std::string decoder;

    // Loop thread only.
    schema::DecodedReceiver::Client receiver;
    bool in_flight = false;
    bool cancelled = false;
    bool ended_sent = false;

    // An engine plugin's subscription, which has no capability: receiver is
    // null, messages go straight to the plugin's runner from the decode lane
    // instead of through the queue below, and the end goes to on_ended in
    // place of DecodedReceiver::ended. Set before the node joins a route and
    // never written again. Both only append to a runner's queue, so neither
    // can hold up the lane that calls forward.
    std::function<void(const DecodedMessage&)> forward;
    std::function<void(std::string_view)> on_ended;

    // Both threads, under `lock`.
    std::mutex lock;
    std::deque<DecodedMessage> queue;
    std::uint64_t dropped_before = 0;
    std::uint64_t messages_sent = 0;
    std::uint64_t messages_dropped = 0;

    // Image events, queued apart from messages and paced by a flight flag of
    // their own, so a burst of rows never holds up a message behind it. A
    // plugin node (forward set) is never given any.
    std::deque<DecodedImageEvent> image_queue;  // under `lock`
    std::uint64_t image_dropped_before = 0;     // under `lock`
    bool image_in_flight = false;               // loop thread only

    // The receiver answered image() unimplemented: a client built before the
    // method existed. Images stop for it; messages carry on. Loop thread only.
    bool images_unsupported = false;
};

// One decoder attached to one receiver, shared by every subscriber to it.
//
// The shape of AudioRoute with a decoder inside it. Its entry in a
// DecodeFanout (or a wideband tap's callable) co-owns it, so a dispatch already in flight when the sink comes off still
// finds live memory, and `owner` is cleared under `lock` so that such a
// dispatch finds null rather than a server that has gone.
struct DecodeFanout;

struct DecodeRoute {
    DecodeRoute(engine::VrxId which, const DecoderSpec& what, engine::Demod demod)
        : vrx(which), spec(what), mode(engine::demod_name(demod)) {}

    const engine::VrxId vrx;
    const DecoderSpec& spec;

    // The receiver's demodulator, which the engine never changes in place,
    // for DecoderBuild: the sideband decides an RTTY decoder's polarity.
    const std::string_view mode;

    // Loop thread only: the token that detaches the sink, and whether the
    // fault below has already been turned into ended() calls.
    engine::AudioSinkId sink = 0;
    bool fault_reported = false;

    // Nonzero for a route fed by a wideband tap instead of a receiver's
    // audio fan-out; end_decoded detaches the tap rather than the sink.
    engine::WidebandTapId wideband_tap = 0;

    // The decode lane this decoder runs on. Loop thread only.
    std::shared_ptr<DecodeLane> lane;

    // For a receiver route: what the lane runs for it, and the fan-out that
    // carries the receiver's chunks to it with the other decoders on that
    // receiver and lane. Loop thread only.
    std::shared_ptr<const LaneWork> work;
    std::shared_ptr<DecodeFanout> fanout;

    // Everything below is under this lock. The decode lane writes the
    // decoder's state and the nodes' queues; the loop thread adds and removes
    // nodes, resets the decoder for a retune and reads the counters.
    std::mutex lock;
    ServerImpl* owner = nullptr;
    std::vector<std::shared_ptr<DecodedNode>> nodes;

    // Built on the first chunk, at that chunk's rate, because the rate a
    // complex tap delivers is the engine's business and is changing. See
    // core/rpc/decoders.h.
    std::unique_ptr<ChunkDecoder> decoder;
    std::uint32_t rate = 0;

    // The retune fence, on exactly RdsRoute::epoch_target's terms. A chunk
    // below the target is the tuning the client left and is discarded.
    std::uint64_t epoch_target = 0;
    std::uint64_t epoch_reached = 0;
    std::uint64_t chunks_discarded = 0;
    [[nodiscard]] bool discarding() const { return epoch_reached < epoch_target; }

    // Messages this decoder has produced, which is what DecodedMessage::
    // sequence counts.
    std::uint64_t sequence = 0;

    // Why this decoder stopped, empty while it has not. Terminal, on
    // RdsRoute::fault's argument: the only refusals are shape, and a retune
    // that changes shape is refused by the engine.
    std::string fault;

    // Scratch the decoder appends into, kept so a busy decoder does not
    // allocate a vector per chunk.
    std::vector<DecodedMessage> scratch;

    // The receiver's granted passband in absolute hertz, for the capture
    // annotations its messages become. Set at attach and on every retune by
    // the loop thread, so the lane never asks the engine per message.
    double freq_lower_hz = 0.0;
    double freq_upper_hz = 0.0;
};

// Every decoder route on one receiver pinned to one lane, behind a single
// audio sink, so the lane takes one job per chunk instead of one per
// decoder. The list is copy on write: the loop thread swaps in a new one,
// and the lane copies the pointer under the lock and runs the routes
// without it, so a decoder busy for most of a second never holds up an
// attach or a removal. A route taken off may still see the chunk already
// in hand; it finds owner null, exactly as a queued job of its own did.
struct DecodeFanout {
    struct Entry {
        std::shared_ptr<const LaneWork> work;
        std::shared_ptr<DecodeRoute> route;  // keeps work's target alive
    };
    using List = std::vector<Entry>;

    engine::AudioSinkId sink = 0;  // loop thread only

    void add(std::shared_ptr<const LaneWork> work, std::shared_ptr<DecodeRoute> route) {
        const std::scoped_lock held(lock);
        auto next = std::make_shared<List>(list != nullptr ? *list : List{});
        next->push_back(Entry{std::move(work), std::move(route)});
        list = std::move(next);
    }

    // Returns whether any route is left.
    bool remove(const DecodeRoute* route) {
        const std::scoped_lock held(lock);
        auto next = std::make_shared<List>(list != nullptr ? *list : List{});
        std::erase_if(*next, [route](const Entry& e) { return e.route.get() == route; });
        const bool left = !next->empty();
        list = std::move(next);
        return left;
    }

    void clear() {
        const std::scoped_lock held(lock);
        list.reset();
    }

    void run(const engine::AudioChunk& chunk) const {
        std::shared_ptr<const List> now;
        {
            const std::scoped_lock held(lock);
            now = list;
        }
        if (now == nullptr) {
            return;
        }
        for (const Entry& e : *now) {
            (*e.work)(chunk);
        }
    }

private:
    mutable std::mutex lock;
    std::shared_ptr<const List> list;
};

// One subscriber to one receiver's passband. Loop thread only, same as
// Subscription above and for the same reasons.
struct PassbandNode : std::enable_shared_from_this<PassbandNode> {
    PassbandNode(schema::PassbandReceiver::Client client, engine::VrxId which,
                 std::uint32_t nth)
        : receiver(kj::mv(client)), vrx(which), every_nth(nth) {}

    schema::PassbandReceiver::Client receiver;
    engine::VrxId vrx;
    std::uint32_t every_nth = 1;
    bool in_flight = false;
    bool cancelled = false;
};

class ServerImpl;

// Whose a receiver is, for the lifetime rule the schema states on addVrx.
//
// session is the creating login's number, zero for a receiver this server did
// not create: one the host process added directly, or one that predates the
// server. keep is the flag addVrx was given. Loop thread only, like every map
// that holds one.
struct VrxOwner {
    std::uint64_t session = 0;
    bool keep = false;

    // Opened by a client through addVrx, as against by a plugin or the trunk
    // follower. Only these go when the lease ends: a plugin's receivers are
    // the plugin's to manage, and it outlives every client.
    bool client = false;
};

// The engine's one lease, docs/superpowers/specs/2026-11-03-single-user-
// engine-design.md. Loop thread only.
//
// sessions maps each claiming session of the holder to the connection it
// arrived on, which is what a takeover closes. A lease is joined by a claim
// carrying the same holder text from any connection, which is how a client
// that opens one connection per session, as the gateway does for its clients,
// stays one user.
struct Lease {
    std::string holder;
    std::string since;
    std::map<std::uint64_t, std::uint64_t> sessions;
};

enum class LeaseMode : std::uint8_t { Claim, TakeOver, Observe };

// One receiver event as it happened, before anybody's point of view is put on
// it. Taken once and shared by every subscriber's queue, so a burst costs one
// status read per event and not one per subscriber.
//
// THE STATUS IS READ WHEN THE EVENT HAPPENS AND NOT WHEN IT IS SENT. A
// subscriber behind its queue would otherwise be told three changes that all
// carry the last tuning, which is a client redrawing the same receiver three
// times and never seeing the two states between. The owner is captured too,
// because a removed is written after the ownership record has gone.
struct VrxEventItem {
    schema::VrxEventKind kind = schema::VrxEventKind::ADDED;
    engine::VrxId vrx;
    VrxOwner owner;
    std::optional<engine::VrxStatus> status;
    TranscribeChoice transcribe = TranscribeChoice::Auto;
    bool transcribing = false;
    std::string reason;
};

// One subscriber to receiver events. Loop thread only, like TranscriptNode.
//
// `session` is the subscribing session's number, which is what every owner
// in the stream is classified against. `known` is every receiver this
// subscriber has been sent added for and not yet removed: changed and removed
// go only to a subscriber that knows the id. That is what keeps an RDS
// companion out of the stream without asking whether it is one at removal
// time, which by then it may no longer be: end_rds_for_vrx forgets the
// companion before a front-end retune reports it removed.
struct VrxEventNode : std::enable_shared_from_this<VrxEventNode> {
    VrxEventNode(schema::VrxEventReceiver::Client client, std::uint64_t subscriber)
        : receiver(kj::mv(client)), session(subscriber) {}

    schema::VrxEventReceiver::Client receiver;
    std::uint64_t session = 0;
    bool in_flight = false;
    bool cancelled = false;
    std::deque<std::shared_ptr<const VrxEventItem>> queue;
    std::set<std::uint32_t> known;
};

// A receiver event subscription's queue, in events. Far past anything a
// healthy client reaches: a trunk tracker opening a receiver per call makes a
// few events a second. A subscriber this far behind has stalled, and it is
// ended rather than thinned, for the reason the schema gives on
// subscribeVrxEvents: a removed lost from the middle leaves a ghost.
constexpr std::size_t kVrxEventQueueDepth = 1024;

// What the engine's sink reaches the server through.
//
// Heap-allocated and co-owned by the sink callable, because the callable
// outlives the Server whenever a dispatch was in flight when the sink was
// cleared. Closing the gate under its own lock is what makes that safe rather
// than merely unlikely.
struct SinkGate {
    std::mutex lock;
    ServerImpl* owner = nullptr;
};

class ServerImpl final : public Server,
                         private kj::TaskSet::ErrorHandler,
                         private plugin::CommandSink {
public:
    explicit ServerImpl(engine::Engine& engine)
        : engine_(engine), gate_(std::make_shared<SinkGate>()) {
        gate_->owner = this;

        // Reserved once so that returning a frame buffer to the pool, which
        // happens under frame_lock_, cannot grow a vector there.
        spare_.reserve(kFrameBuffers);
    }

    // noexcept because Server's destructor is, and kj::Own's is not: a member
    // Own throwing on the way out would terminate rather than propagate. The
    // alternative is changing a frozen header.
    ~ServerImpl() noexcept override { stop(); }

    [[nodiscard]] Status start(const ServerOptions& options);

    // Installs the spectrum sink, or reports why the engine refused.
    //
    // Called from create() and again from subscribeSpectrum. The retry is not
    // belt and braces: Engine::set_spectrum_sink fails before a source is
    // open, and a server constructed in that window would otherwise stay
    // spectrum-deaf for the rest of its life even once the source arrived.
    [[nodiscard]] Status ensure_sink();

    [[nodiscard]] std::uint16_t port() const override {
        return port_.load(std::memory_order_acquire);
    }

    [[nodiscard]] std::uint64_t frames_sent() const override {
        return frames_sent_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t frames_dropped() const override {
        return frames_dropped_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] ServerLoad load() const override {
        ServerLoad out;
        out.detector_frames = load_->detector_frames.load(std::memory_order_relaxed);
        out.detector_frames_shed = load_->detector_frames_shed.load(std::memory_order_relaxed);
        out.detector_ns = load_->detector_ns.load(std::memory_order_relaxed);
        out.detector_max_ns = load_->detector_max_ns.load(std::memory_order_relaxed);
        out.tier_two_ns = load_->tier_two_ns.load(std::memory_order_relaxed);
        out.detect_poll_wait_ns = load_->detect_poll_wait_ns.load(std::memory_order_relaxed);
        out.detect_polls = load_->detect_polls.load(std::memory_order_relaxed);
        out.decode_chunks = load_->decode_chunks.load(std::memory_order_relaxed);
        out.decode_ns = load_->decode_ns.load(std::memory_order_relaxed);
        out.voice_chunks = load_->voice_chunks.load(std::memory_order_relaxed);
        out.voice_ns = load_->voice_ns.load(std::memory_order_relaxed);
        out.rds_ns = load_->rds_ns.load(std::memory_order_relaxed);
        out.audio_ns = load_->audio_ns.load(std::memory_order_relaxed);
        for (const auto& lane : lanes_) {
            const DecodeLaneStats lane_stats = lane->stats();
            out.lane_posted += lane_stats.posted;
            out.lane_dropped += lane_stats.dropped;
            out.lane_waits += lane_stats.waits;
            out.lane_busy_ns += lane_stats.busy_ns;
            out.lane_latency_ns += lane_stats.latency_ns;
            out.lane_latency_max_ns = std::max(out.lane_latency_max_ns, lane_stats.latency_max_ns);
        }
        for (const auto& lane : event_lanes_) {
            const DecodeLaneStats lane_stats = lane->stats();
            out.event_lane_posted += lane_stats.posted;
            out.event_lane_dropped += lane_stats.dropped;
            out.event_lane_busy_ns += lane_stats.busy_ns;
            out.event_lane_latency_ns += lane_stats.latency_ns;
            out.event_lane_latency_max_ns =
                std::max(out.event_lane_latency_max_ns, lane_stats.latency_max_ns);
        }
        return out;
    }

    void stop() override;

    [[nodiscard]] engine::Engine& engine() { return engine_; }

    // ServerOptions::vocoders, null when the host did not scan.
    [[nodiscard]] const decode::VocoderPluginSet* vocoders() const { return vocoders_; }

    // ServerOptions::signal_decoders, null when the host did not scan.
    [[nodiscard]] const decode::SignalDecoderSet* signal_set() const { return signal_set_; }

    // Signal decoder plugins on receivers. Event loop thread, all of them.
    [[nodiscard]] Expected<SignalDecoderStatus> set_signal_decoder(engine::VrxId vrx, bool on,
                                                                   const std::string& plugin);
    [[nodiscard]] Status select_signal_program(engine::VrxId vrx, std::uint32_t program);
    [[nodiscard]] Expected<SignalDecoderStatus> signal_decoder_status(engine::VrxId vrx);

    // The receiver, or the front end under it, has moved.
    void follow_signal_decoder(engine::VrxId vrx);
    void end_signal_decoder(engine::VrxId vrx);

    // Lets go of decoders that have ended, once nobody hears them and the
    // plugin has come back.
    void reap_signal_decoders();

    // Engine completion thread.
    [[nodiscard]] Status on_frame(const engine::SpectrumFrame& frame);

    // Engine completion thread, for one receiver.
    [[nodiscard]] Status on_passband_frame(const engine::PassbandFrame& frame);

    // Event loop thread.
    void add_subscription(std::shared_ptr<Subscription> subscription);
    void end_subscription(const std::shared_ptr<Subscription>& subscription);

    // Event loop thread. Installs the engine's per-receiver passband sink on
    // the first subscriber to that receiver and takes it off with the last,
    // which is what makes a transform nobody is watching cost nothing.
    [[nodiscard]] Status add_passband(std::shared_ptr<PassbandNode> node);
    void end_passband(const std::shared_ptr<PassbandNode>& node);

    // The engine's completion thread for a receiver's own audio and a decode
    // lane for a voice route, with route.lock already held by the work that
    // got here. Always answers success: a subscriber that
    // cannot keep up counts a drop of its own, and failing here would fail
    // the dispatch and end the run over one slow socket.
    [[nodiscard]] Status on_audio_chunk(AudioRoute& route, const engine::AudioChunk& chunk);

    // Event loop thread. Attaches the engine sink on the first subscriber to
    // a receiver and detaches it with the last, so a receiver nobody is
    // listening to costs nothing on the wire. The status is the receiver's
    // as subscribeAudio read it: its mode decides whether the route carries
    // the receiver's output or a p25p1 receiver's voice, and its tuning
    // epoch is where a voice route's fence starts.
    [[nodiscard]] Status add_audio(std::shared_ptr<AudioNode> node,
                                   const engine::VrxStatus& status);

    // on_audio_chunk's thread, with route.lock held. Queues one chunk's
    // samples on every subscriber of the route. Split out of on_audio_chunk
    // so the voice route queues what it made through the same eviction and
    // accounting as the receiver's own audio.
    void queue_audio(AudioRoute& route, std::span<const float> samples, std::uint64_t start,
                     std::uint32_t rate, std::uint16_t channels, bool squelch_open);

    // Event loop thread. The voice routes' fence and decoder state, on
    // reset_decoded_for_vrx's terms: a retune clears what the voice stream
    // held and silences chunks from the old tuning.
    void reset_audio_for_vrx(engine::VrxId vrx, std::uint64_t epoch_target);
    void end_audio(const std::shared_ptr<AudioNode>& node);

    // Event loop thread. Tells every subscriber on this receiver that no
    // further chunk is coming, then ends them. Called when a receiver is
    // removed through this session: silence is what a quiet channel sounds
    // like, so a stream that simply stops is indistinguishable from one
    // nobody is talking on.
    //
    // kj::StringPtr AND NOT std::string_view, WHICH IS NOT A STYLE CHOICE
    //
    // This took a string_view and handed it to kj::StringPtr(const char*,
    // size_t), whose contract is a NUL-terminated buffer: its constructor
    // reads text[size] to assert the terminator is there. A string_view
    // carries no such promise, so that read was one byte past the view. The
    // one call site passes a literal and the byte it read was the literal's
    // own NUL, which is why it never showed up. Taking kj::StringPtr moves
    // the requirement into the type, where a caller with a std::string
    // substring cannot satisfy it by accident.
    void end_audio_for_vrx(engine::VrxId vrx, kj::StringPtr reason);

    // Speech to text. Loop thread, except feed_* which run on a decode lane
    // under the tap's lock. core/rpc/revenant.capnp, "Speech to text", is the
    // contract.
    [[nodiscard]] bool transcription_available() const { return transcriber_ != nullptr; }
    void set_transcription(bool on);
    void write_transcription_status(schema::TranscriptionStatus::Builder out) const;
    // setPluginReceivers. Loop thread.
    void set_plugin_receivers(bool allowed);
    // P25 trunk following, setTrunkFollow and the two beside it. Loop thread.
    [[nodiscard]] Status trunk_follow(engine::VrxId control, bool on, std::uint32_t max);
    [[nodiscard]] Status set_trunk_rules(engine::TrunkRules rules);
    void write_trunk_status(schema::TrunkStatus::Builder out) const;
    [[nodiscard]] Status set_vrx_transcribe(engine::VrxId vrx, TranscribeChoice choice);
    [[nodiscard]] TranscribeChoice transcribe_choice(engine::VrxId vrx) const;
    [[nodiscard]] bool transcribing(engine::VrxId vrx) const {
        return transcript_taps_.contains(vrx.value);
    }
    void add_transcript_node(std::shared_ptr<TranscriptNode> node);
    void end_transcript_node(const std::shared_ptr<TranscriptNode>& node);
    void feed_analog_tap(TranscriptTap& tap, const engine::AudioChunk& chunk);

    // Event loop thread. One ended() on one subscription, at most once for
    // the life of that subscription, best effort and never retried. Split
    // out because two paths end a stream the client did not ask to end and
    // both owe it the same call: a receiver removed, and a chunk call the
    // receiver itself failed.
    //
    // It does NOT check node->cancelled. The delivery-failure path sets
    // that flag before it gets here, because the node is finished either
    // way; a caller that must not speak to a client-cancelled subscription
    // checks the flag itself, which is what end_audio_for_vrx does.
    void send_audio_ended(const std::shared_ptr<AudioNode>& node, kj::StringPtr reason);

    // Event loop thread. Queues a listing for the worker and hands back a
    // promise this loop resolves when the worker is done. See the note at the
    // top: this is the only engine-facing call that opens hardware, and the
    // loop must stay free while it runs.
    [[nodiscard]] kj::Promise<SourceListing> list_sources();

    // Event loop thread. Opens and closes the engine's source, and takes this
    // server's own source-derived state down with it.
    //
    // WHY THE SERVER HAS TO DO ANYTHING AT ALL, given the engine tears its own
    // graph down. Everything this class holds that describes a stream outlives
    // that graph, and each piece fails differently if it is left:
    //
    //   sink_installed_ is sticky, so the next subscribeSpectrum would find it
    //   set, skip ensure_sink, and hand back a subscription nothing feeds.
    //
    //   The detector is sized against the old geometry, in bins. Fed the next
    //   source's frames it would either refuse them or, at a matching bin
    //   count and a different bin width, report tracks at frequencies that do
    //   not exist.
    //
    //   Audio routes, passband nodes and RDS decoders name receivers that went
    //   with the graph, and each holds an engine sink token for one. Left
    //   alone they are dropped one at a time by whoever happens to ask about
    //   that id again, which after a close is nobody.
    //
    //   The pending frame copies are the old stream's last frames, numbered in
    //   its sample indices, queued to be delivered after the close.
    //
    // ORDER: detach from the engine while the graph still exists, then close.
    // The reverse leaves the engine destroying sinks this server believes it
    // still owns.
    //
    // It runs on the loop thread, which is what makes the loop-thread-only
    // maps readable here at all. stop() does the same walk and has to join the
    // loop first; this is called from a Cap'n Proto method and is already
    // there.
    void release_source_state(kj::StringPtr reason);
    [[nodiscard]] Status open_source(std::string_view uri);
    [[nodiscard]] Status close_source();

    // Event loop thread, all three. See the detector notes at the top of the
    // file for why the object is built on demand and locked as a whole.
    [[nodiscard]] Status ensure_detector();
    // Keeps the listening watch on for kSpeechWatchNs from now.
    void want_speech() {
        speech_wanted_until_ns_.store(engine::load_clock_ns() + kSpeechWatchNs,
                                      std::memory_order_relaxed);
    }

    [[nodiscard]] Expected<DetectionSnapshot> detections(double min_confidence,
                                                        double min_margin);
    [[nodiscard]] Status set_detection_threshold(double threshold_db);

    // The sigid lane, with detect_lock_ already held and a detector that has
    // just taken a frame. Does nothing until the detector decides.
    //
    // WHAT THIS USED TO SAY: "Completion thread". See THE SIGID LANE.
    void observe_front_end();

    // THE SIGID LANE and THE DECODE LANES, on the members. offer_to_sigid is
    // the completion thread's; run_sigid, sigid_consume and
    // publish_detections_locked are the lane's, the last with detect_lock_
    // held; withdraw_detections_locked is whoever throws the detector away,
    // with detect_lock_ held; start_lanes is start()'s and stop_sigid is
    // stop()'s.
    [[nodiscard]] static bool runs_unthrottled(const engine::Engine& engine);
    [[nodiscard]] bool source_unthrottled() const;
    [[nodiscard]] engine::AudioSink lane_sink(std::shared_ptr<DecodeLane> lane,
                                              std::shared_ptr<const LaneWork> work);
    static void drain_lane(const std::shared_ptr<DecodeLane>& lane);
    void offer_to_sigid(const engine::SpectrumFrame& frame);
    void run_sigid();

    // One frame on its way to the sigid lane. See THE SIGID LANE.
    struct DetectSlot {
        FrameCopy copy;
        std::uint64_t generation = 0;
        bool may_shed = true;
    };
    void sigid_consume(const DetectSlot& slot);
    void publish_detections_locked();
    void withdraw_detections_locked();
    [[nodiscard]] Status start_lanes(const ServerOptions& options);
    void stop_sigid();

    // Event loop thread. What the monitor last said, or an Unmeasured
    // reading when nothing has asked for detections.
    [[nodiscard]] detect::FrontEndObservation front_end();

    // Event loop thread, all five.
    //
    // rds_station and set_rds_region both build the decoder if there is not
    // one, so the four conditions are checked on whichever call comes first
    // and a client presetting a region is told about an unsuitable receiver
    // then rather than at its first poll.
    [[nodiscard]] Expected<RdsSnapshot> rds_station(engine::VrxId vrx);
    [[nodiscard]] Status set_rds_region(engine::VrxId vrx, decode::Region region);

    // Detaches the sink and drops the decoder. Called when a receiver is
    // removed through this session, and again by any poll that finds the
    // receiver gone, so a removal this session never saw is still cleaned up
    // the first time anybody asks.
    void end_rds_for_vrx(engine::VrxId vrx);

    // Clears one decoder's accumulated state, keeping its region and its
    // sink. Called after a retune: PS, RadioText and the AF list belong to
    // the station that was tuned, and a receiver moved to another frequency
    // would otherwise assemble one station's text over another's.
    // epoch_target is VrxStatus::tuning_epoch read AFTER the retune was
    // queued. Taken as an argument rather than read here, so that a
    // receiver that vanished between the retune and this call is reported
    // to the caller who can still answer, instead of leaving a fence this
    // function could only guess at.
    void reset_rds_for_vrx(engine::VrxId vrx, std::uint64_t epoch_target);

    // Event loop thread. Throws away everything this server holds that was
    // measured against the front end's old centre, after a retune the
    // engine has already applied.
    //
    // TWO THINGS, AND NEITHER OF THEM IS SAMPLES. The wideband detector is
    // dropped, so the next detections call rebuilds it with the new
    // sourceCenter and no tracks: every track it held was a measurement of
    // a band that is not there any more, and its absolute centre was
    // computed by adding a constant that has changed. Every RDS decoder is
    // cleared and fenced, on exactly the terms setVrxParams clears one,
    // because each receiver is now pointed at a different transmitter.
    //
    // The decoders are fenced against the epoch the ENGINE moved.
    // Engine::set_source_center re-queues every receiver's own params so
    // the graph advances its tuning epoch, which is what makes the existing
    // per-receiver fence work for a change that is not per receiver. Read
    // here and after the tune, for the reason setVrxParams reads it after
    // its own: the target is the epoch this receiver's chunks will carry
    // once everything queued has been applied.
    void forget_across_retune();

    // Everything above the engine that a front-end retune takes down, shared
    // by a retune asked for and one a capture replay followed: removals
    // cleaned up with a reason each, the detector and decoders forgotten,
    // and SOURCE_RETUNED sent. `reasons` gets one sentence per removal.
    void after_source_retuned(const engine::SourceRetune& landed,
                              std::vector<std::string>& reasons);

    // The detector half of the above and nothing else, for a change that
    // moves every absolute frequency without moving the radio: a new crystal
    // correction relabels the span, so each track's centre was computed from
    // a constant that has changed, while every receiver is still hearing the
    // transmitter it was and its decoders are left alone.
    void forget_detector();

    // Hands every track the detector still holds to the engine's capture as
    // ended. Called BEFORE anything that closes the open segment, a retune, a
    // recalibration or a close, because the writer discards an annotation
    // whose segment has already closed, and those tracks all belong to it.
    void flush_capture_annotations();

    // Builds one, attaches its sink and records it. Split out because both
    // entry points above reach it and both have already asked the engine
    // for the receiver's status, which this needs and must not ask twice:
    // the receiver could be removed between the two calls.
    // The route for a listener's receiver: start_rds on the receiver itself
    // when it carries a composite, and otherwise on a companion it opens.
    // GitHub issue #1: raising a stereo WFM receiver to the composite rate
    // made it mono, so the composite is fetched from beside it instead.
    [[nodiscard]] Expected<std::shared_ptr<RdsRoute>> open_rds(const engine::VrxStatus& listener,
                                                               decode::Region region);

    // Moves a listener's companion with it on a retune. Loop thread.
    void retune_rds_companion(engine::VrxId listener, const engine::VrxParams& params);

    // Whether a receiver is a companion, which no client listing shows.
    [[nodiscard]] bool is_rds_companion(engine::VrxId vrx) const {
        return rds_companions_.contains(vrx.value);
    }

    // `key` is the listener's receiver the route is filed under, which is
    // status.id unless the route reads a companion.
    [[nodiscard]] Expected<std::shared_ptr<RdsRoute>> start_rds(
        const engine::VrxStatus& status, decode::Region region,
        std::optional<engine::VrxId> key = std::nullopt);

    // Event loop thread, all of them. The receiver lifetime rule.
    //
    // open_session hands a new login its number. record_vrx notes who created
    // a receiver and whether it asked to keep it; owner_of reads that back for
    // VrxStatus. end_session is called by a session's destructor and removes
    // every receiver that session created and did not keep.
    [[nodiscard]] std::uint64_t open_session() { return next_session_++; }
    void record_vrx(engine::VrxId vrx, std::uint64_t session, bool keep, bool client = false);
    [[nodiscard]] VrxOwner owner_of(engine::VrxId vrx) const;
    void end_session(std::uint64_t session);

    // The lease. Loop thread, all of them.
    //
    // join_lease is login's half: a claim takes a free lease or joins one held
    // under the same holder text and is otherwise refused with the message
    // the schema fixes; a takeover evicts whoever holds it. holds_lease is
    // what a claiming session checks on every call, so one evicted by a
    // takeover is refused in the window before its connection closes.
    // end_session releases the lease when the holder's last claiming session
    // goes, and only then removes the receivers clients opened without keep.
    [[nodiscard]] Status join_lease(std::uint64_t session, std::uint64_t connection,
                                    std::string holder, LeaseMode mode);
    [[nodiscard]] bool holds_lease(std::uint64_t session) const;
    [[nodiscard]] const std::optional<Lease>& lease() const { return lease_; }
    [[nodiscard]] const std::string& last_taken_by() const { return last_taken_by_; }

    // The accept loop's registry of live connections, so a takeover can
    // close the evicted holder's. Set and cleared by serve().
    struct Connections;
    void close_connections_later(std::vector<std::uint64_t> connections,
                                 kj::Promise<void> after);

    // Everything this server holds about a receiver the engine has just
    // removed, taken down in one place so that removeVrx and a session ending
    // cannot come to differ. Audio subscribers are told why; the RDS decoder
    // goes; the ownership record goes.
    //
    // The two display streams need nothing here, because a receiver removed
    // out from under one freezes a picture and a frozen picture is visible
    // from across the room. Audio goes quiet instead, and a quiet channel with
    // the squelch shut sounds identical, so the subscriber is told in words.
    void after_vrx_removed(engine::VrxId vrx, kj::StringPtr reason);

    // Receiver events for clients, the schema's subscribeVrxEvents. Loop
    // thread, all of them.
    //
    // add_vrx_event_node replays every receiver that exists into the new
    // node's queue before it joins the list, so nothing that happens after
    // can overtake the replay. The three announce_* are the hooks: added from
    // record_vrx, changed from after_vrx_retuned, removed from
    // after_vrx_removed and, for every receiver at once, release_source_state.
    // Each of them reads the ownership record, so removed has to run before
    // the record is erased.
    //
    // vrx_owner_kind classifies a creator against the session asking, by
    // emit_plugin_event's rule turned round for a client, and
    // write_owned_vrx_status is vrxStatus's answer, shared so an event's
    // status and a poll's cannot come to differ.
    void add_vrx_event_node(const std::shared_ptr<VrxEventNode>& node);
    void end_vrx_event_node(const std::shared_ptr<VrxEventNode>& node);
    void announce_vrx_added(engine::VrxId vrx);
    void announce_vrx_changed(engine::VrxId vrx);
    void announce_vrx_removed(engine::VrxId vrx, kj::StringPtr reason);
    [[nodiscard]] std::shared_ptr<const VrxEventItem> capture_vrx(schema::VrxEventKind kind,
                                                                  engine::VrxId vrx,
                                                                  std::string reason = {});
    [[nodiscard]] std::pair<schema::VrxOwnerKind, std::string> vrx_owner_kind(
        std::uint64_t creator, std::uint64_t asker) const;
    void write_owned_vrx_status(schema::VrxStatus::Builder out, const engine::VrxStatus& status,
                                const VrxOwner& owner, TranscribeChoice transcribe,
                                bool transcribing, std::uint64_t asker) const;

    // Decoded messages. Event loop thread unless marked.
    //
    // add_decoded attaches the decoder on the first subscriber to it on that
    // receiver and joins the node to it after that; `status` is the receiver
    // as the caller already read it, for the fence's starting epoch.
    // end_decoded takes one node off and the decoder with the last.
    // end_decoded_for_vrx tells every subscriber on a receiver why its stream
    // stopped and ends them, for a removal. reset_decoded_for_vrx clears and
    // fences every decoder on a receiver, for a retune.
    [[nodiscard]] Status add_decoded(std::shared_ptr<DecodedNode> node,
                                     const engine::VrxStatus& status, const DecoderSpec& spec);
    // A decoder on a wideband tap. The node's vrx is the route's own number
    // at or above kWidebandRouteBase, never a receiver. Returns the rate the
    // tap runs at.
    [[nodiscard]] Expected<dsp::SampleRate> add_wideband_decoded(
        std::shared_ptr<DecodedNode> node, const DecoderSpec& spec, dsp::Hertz offset);
    [[nodiscard]] engine::VrxId next_wideband_route() {
        return engine::VrxId{kWidebandRouteBase + next_wideband_route_++};
    }
    void end_decoded(const std::shared_ptr<DecodedNode>& node);
    void end_decoded_for_vrx(engine::VrxId vrx, kj::StringPtr reason);
    void reset_decoded_for_vrx(engine::VrxId vrx, const engine::VrxStatus& status);
    [[nodiscard]] Expected<DecodedStats> decoded_stats(DecodedNode& node);

    // The decoded half of the capture annotations. note_decoded hands one
    // message to decode_annotator_ from a decode lane with route.lock held;
    // the rest close spans for a receiver that moved or went, let spans past
    // their gap go, and close everything at the end of a stream.
    void note_decoded(const DecodeRoute& route, const DecodedMessage& message);
    void close_decoded_annotations(engine::VrxId vrx);
    void advance_decoded_annotations();
    void finish_decoded_annotations();

    // A decode lane, with route.lock held by the lane's work for the route.
    // Never fails anything: a decoder that refuses records a fault and
    // the loop turns it into ended() calls, on the argument decode_rds_chunk
    // makes for RDS.
    void on_decoded_chunk(DecodeRoute& route, const engine::AudioChunk& chunk);

    // Any thread. Rings the bell the loop thread is waiting on, taken rather
    // than borrowed so a burst rings it once.
    void wake_loop();

    // What follows a receiver's params changing, whoever changed them: the
    // decoders on it are cleared and fenced, its RDS companion follows it,
    // and the plugins hear about it. Split out of setVrxParams so a plugin's
    // set_vrx_center takes exactly the same path. Loop thread.
    [[nodiscard]] Status after_vrx_retuned(engine::VrxId vrx, const engine::VrxParams& params);

    // Retunes the front end and takes down everything the engine removed,
    // for setSourceCenter and for a plugin alike. `reasons` gets one sentence
    // per removal, in the engine's order. Loop thread.
    [[nodiscard]] Expected<engine::SourceRetune> retune_source(
        std::int64_t wanted, std::vector<std::string>& reasons);

    // Takes the retunes a capture replay followed between segments and does
    // for each what retune_source does after its tune. Loop thread.
    void follow_engine_retunes();

    // ServerOptions::engine_plugins, null when the host did not scan.
    [[nodiscard]] const plugin::EnginePluginSet* engine_plugins() const {
        return engine_plugins_;
    }

    // Whether the plugin at `index` in engine_plugins()->modules() is running.
    [[nodiscard]] bool plugin_running(std::size_t index) const;

    // The rolling capture, browsed. Answered on the capture worker and
    // resolved on the loop thread, where the caller writes the results; each
    // is refused when the engine keeps no capture.
    [[nodiscard]] kj::Promise<CaptureCatalog> capture_catalog(std::int64_t from_ns,
                                                              std::int64_t to_ns);
    [[nodiscard]] kj::Promise<CaptureSearchResult> capture_search(capture::Query query,
                                                                  std::uint32_t limit);
    [[nodiscard]] kj::Promise<std::vector<CaptureBucket>> capture_occupancy(
        capture::OccupancyRequest request);

private:
    void serve(ServerOptions options);
    [[nodiscard]] kj::Promise<void> accept_loop(kj::ConnectionReceiver& listener, Token token);
    void forget_connection(std::uint64_t connection);
    void announce(Status status);

    void run_listings();
    void close_listings();

    // `work` runs on the capture worker; its answer resolves the promise on
    // the loop thread that made it.
    template <typename T>
    [[nodiscard]] kj::Promise<T> on_capture_worker(std::function<Expected<T>()> work);
    void run_capture_jobs();
    void close_capture_jobs();

    // Capture worker only. The catalog refreshed, or null when the root does
    // not exist yet because no stream has been recorded.
    [[nodiscard]] Expected<const capture::Catalog*> fresh_catalog();

    // Capture worker only. The segments with their annotations as search.h
    // wants them, read through annotation_cache_. A meta that will not read
    // is named in `skipped` and left out.
    [[nodiscard]] std::vector<capture::IndexedSegment> indexed_segments(
        std::span<const capture::CatalogSegment> segments, std::vector<std::string>& skipped);

    [[nodiscard]] kj::Promise<void> pump();
    void drain();
    void fan_out(const engine::SpectrumFrame& frame);
    void deliver(Subscription& subscription, const engine::SpectrumFrame& frame);
    void drop_cancelled();
    void refresh_subscriber_summary();

    void drain_passbands();
    void fan_out_passband(const engine::PassbandFrame& frame);
    void deliver_passband(PassbandNode& node, const engine::PassbandFrame& frame);
    void detach_passband_sink(engine::VrxId vrx);

    void drain_audio();
    void pump_audio(const std::shared_ptr<AudioNode>& node);

    void drain_decoded();

    // Runs drain_decoded again after kDecodedRetryDelay, once however often
    // it is asked, for the routes a pass skipped because a lane held them.
    void retry_drain_decoded();
    bool decoded_retry_pending_ = false;  // loop thread only
    static constexpr kj::Duration kDecodedRetryDelay = 20 * kj::MILLISECONDS;
    void pump_decoded(const std::shared_ptr<DecodedNode>& node);
    void send_decoded_backlog(const std::shared_ptr<DecodedNode>& node);
    void send_decoded_ended(const std::shared_ptr<DecodedNode>& node, kj::StringPtr reason);
    void end_decode_route(const std::shared_ptr<DecodeRoute>& route, kj::StringPtr reason);

    // route.lock held. Stamps what the decoder left in route.scratch with the
    // receiver and the decoder's sequence and queues it on every node.
    void enqueue_decoded(DecodeRoute& route);

    // route.lock held. Moves what the decoder left in image_events() onto
    // every capability node's image queue, stamped with vrx and decoder.
    void enqueue_images(DecodeRoute& route);

    // Loop thread. One image event in flight per subscription.
    void pump_images(const std::shared_ptr<DecodedNode>& node);

    // Engine plugins. start_plugins and stop_plugins run on the thread that
    // calls start() and stop(); everything else on the loop thread except the
    // two CommandSink calls, which come from a plugin's thread.
    void start_plugins(const ServerOptions& options);
    void stop_plugins();
    std::int32_t post_command(plugin::Command command) override;
    void plugin_log(std::size_t plugin, std::uint32_t level, std::string message) override;
    void drain_plugin_commands();
    void run_plugin_command(plugin::Command& command);
    [[nodiscard]] Expected<std::uint32_t> plugin_add_vrx(std::size_t plugin,
                                                         const plugin::AddVrxCommand& command);
    [[nodiscard]] Status plugin_subscribe(std::size_t plugin,
                                          const plugin::SubscribeDecodedCommand& command);
    [[nodiscard]] Status plugin_unsubscribe(std::size_t plugin,
                                            const plugin::UnsubscribeDecodedCommand& command);
    [[nodiscard]] Status plugin_owns(std::size_t plugin, std::uint32_t vrx) const;

    // Hands one event to every plugin, with VRX owner set from each plugin's
    // point of view when `about` names a receiver. Loop thread.
    void emit_plugin_event(const plugin::Event& event,
                           std::optional<engine::VrxId> about = std::nullopt);
    [[nodiscard]] plugin::Event vrx_event(std::uint32_t type, engine::VrxId vrx) const;

    void taskFailed(kj::Exception&&) override {
        // Every send already carries its own error handler, which ends the
        // subscription. Anything reaching here is not attributable to one
        // client, and tearing the loop down over it would take every other
        // client with it.
    }

    engine::Engine& engine_;
    const decode::VocoderPluginSet* vocoders_ = nullptr;
    const decode::SignalDecoderSet* signal_set_ = nullptr;

    // One signal decoder on a receiver. A decoder that ended by itself keeps
    // its slot, with the tap gone, so that its reason can be read.
    struct SignalSlot {
        std::shared_ptr<SignalDecoderRun> run;
        engine::WidebandTapId tap = 0;
    };

    // Turned off, and kept until the plugin has returned from its last call
    // and the listener has been faded back.
    struct RetiringSignal {
        std::uint32_t vrx = 0;
        std::shared_ptr<SignalDecoderRun> run;
    };

    // Event loop thread only.
    std::map<std::uint32_t, SignalSlot> signal_slots_;
    std::vector<RetiringSignal> signal_retiring_;

    // One per module in engine_plugins_, in the same order, so a Command's
    // plugin index is a position in both. Reserved before the first runner
    // starts and never resized, because a forward closure holds a pointer to
    // a runner. `session` is the plugin's number in vrx_owners_, which is what
    // makes a receiver it opened its own. `decoded` is loop thread only.
    struct PluginSlot {
        std::unique_ptr<plugin::EnginePluginRunner> runner;
        std::uint64_t session = 0;
        std::map<std::pair<std::uint32_t, std::string>, std::shared_ptr<DecodedNode>> decoded;
    };
    const plugin::EnginePluginSet* engine_plugins_ = nullptr;
    std::vector<PluginSlot> plugins_;

    // setPluginReceivers. Loop thread.
    bool plugin_receivers_allowed_ = true;
    std::function<void(std::string_view)> plugin_log_;

    // Commands from every plugin, in arrival order, for the loop to run.
    // Bounded so a plugin issuing commands in a tight loop is told so rather
    // than growing this without end.
    static constexpr std::size_t kPluginCommandDepth = 4096;
    std::mutex plugin_command_lock_;
    std::deque<plugin::Command> plugin_commands_;
    bool plugin_commands_closed_ = false;

    // P25 trunk following. Everything but `inbox` is loop thread; the decode
    // lanes append to the inbox and the loop drains it in drain_trunk. A stop
    // tears all of it down: nothing carries from one run of following to the
    // next, and the follower only ever holds the calls on the air.
    struct TrunkInbox {
        std::mutex lock;
        std::deque<DecodedMessage> messages;
        bool control_ended = false;
    };
    struct TrunkState {
        std::uint64_t session = 0;
        std::optional<engine::VrxId> control;
        std::shared_ptr<DecodedNode> control_node;
        std::map<std::uint64_t, std::shared_ptr<DecodedNode>> voice_nodes;
        std::unique_ptr<engine::TrunkFollower> follower;
        decode::P25TrunkReader reader;
        engine::TrunkRules rules;
        std::uint32_t max_followers = 2;
        std::optional<std::pair<std::int64_t, std::int64_t>> span;
        std::uint64_t tsbks = 0;
        std::uint64_t grants = 0;
        std::chrono::steady_clock::time_point epoch;
        std::int64_t epoch_wall_ns = 0;
        std::string note;
        std::shared_ptr<TrunkInbox> inbox = std::make_shared<TrunkInbox>();
        // Bumped on every start and stop and folded into the revision
        // trunkStatus reports, so a client polling by revision sees following
        // switch on and off even when no call changed.
        std::uint64_t generation = 0;
        // Where the control channel's receiver sat when following started,
        // absolute, so a retune can tell a fine-tuning nudge from a move.
        std::int64_t control_hz = 0;
    };
    TrunkState trunk_;
    [[nodiscard]] double trunk_now() const;
    [[nodiscard]] Expected<std::shared_ptr<DecodedNode>> trunk_subscribe(engine::VrxId vrx);
    void drain_trunk();
    void trunk_apply();
    void trunk_stop(const std::string& reason);
    void trunk_vrx_removed(engine::VrxId vrx);

    // Front-end retunes since the source opened, which is what a plugin's
    // SOURCE_RETUNED carries as epoch. Loop thread.
    std::uint64_t source_retunes_ = 0;
    std::shared_ptr<SinkGate> gate_;

    std::thread loop_;
    std::promise<Status> ready_;
    bool announced_ = false;  // loop thread only

    std::mutex stop_lock_;
    bool stopped_ = false;

    std::mutex sink_lock_;
    bool sink_installed_ = false;

    // Set by stop() under sink_lock_, which is the whole point of it. A
    // subscribeSpectrum waiting on that lock would otherwise install a sink
    // on the engine after stop() had taken one off, and stop() is past that
    // section by then, so nothing would ever remove the replacement.
    //
    // IT GATES AN INSTALL AND NEVER A REMOVAL, and reading it as one flag
    // for both is how three separate sinks came to be left on the engine
    // for the rest of its life. stop() sets it while the loop thread is
    // still running and walks its sink maps only after joining that thread,
    // so a teardown in between erases its own entry and then finds itself
    // forbidden to detach, leaving stop()'s walk nothing to find.
    // end_rds_for_vrx, detach_passband_sink and end_audio each retract that
    // in place. A removal after the flag is set is always allowed: stop()
    // itself detaches after setting it.
    bool sink_closed_ = false;

    // The listing worker. Started on the first listSources rather than at
    // startup, because a server nobody asks never needs it, and joined by
    // stop() before the event loop is torn down.
    std::thread listings_thread_;
    std::mutex listing_lock_;
    std::condition_variable listing_wake_;
    std::deque<ListingFulfiller> listings_;
    bool listings_closed_ = false;

    // The capture worker, on the listing worker's terms: started on the first
    // capture call, joined by stop() while the loop can still be armed. Its
    // own thread because refreshing a catalog of thousands of metas, or
    // reading every one for a search, is disk work the loop must not wait on.
    //
    // A job is called with true to run and false to be rejected unrun.
    using CaptureJob = std::function<void(bool run)>;
    std::thread capture_thread_;
    std::mutex capture_jobs_lock_;
    std::condition_variable capture_wake_;
    std::deque<CaptureJob> capture_jobs_;
    bool capture_jobs_closed_ = false;

    // EngineConfig::capture's root as UTF-8, empty when there is none. Set in
    // start() and never again.
    std::string capture_root_;

    // The capture worker's alone. One catalog for the life of the server,
    // refreshed rather than reopened, so a call after the first parses only
    // the metas closed since. The annotation cache is keyed by meta path and
    // checked against the meta's size, the catalog's own change signal.
    struct CachedMeta {
        std::uint64_t meta_bytes = 0;
        std::vector<capture::StoredAnnotation> annotations;
        std::vector<capture::IndexStamp> stamps;
    };
    std::optional<capture::Catalog> catalog_;
    std::map<std::string, CachedMeta> annotation_cache_;

    // The wideband detector, and everything about it.
    //
    // detecting_ is the completion thread's cheap way to skip handing a
    // frame to the sigid lane on a server nobody has asked for detections,
    // and ensure_detector's way to answer a poll without detect_lock_. It is
    // set once, after the detector exists, and cleared once: by a consume()
    // that refuses a frame, by a retune or a close that throws the detector
    // away, or by stop(). A frame offered on a stale read is dropped by the
    // lane's generation check, so the worst a stale read costs is one copy.
    //
    // Nothing else clears it. A client disconnecting does not, which is the
    // decision the note at the top of this file argues.
    std::mutex detect_lock_;
    std::atomic<bool> detecting_{false};
    std::optional<detect::Detector> detector_;

    // Tier two, which is what puts a label on a detection: it submits the
    // detector's tracks to the engine's probe pool and records what comes
    // back. Built with the detector when the engine has a pool and not
    // otherwise, so a server on an engine with EngineConfig::probe_receivers
    // at zero labels nothing and every detection crosses the wire unknown.
    //
    // Under detect_lock_ and stepped on the sigid lane after the consume
    // that decided, once per decision, which is the one producer and one
    // consumer core/engine/probe.h asks for: nothing else submits to the
    // pool. WHAT THIS USED TO SAY: "stepped on the completion thread inside
    // on_frame". See THE SIGID LANE below.
    std::optional<detect::TierTwo> tier_two_;       // detect_lock_
    dsp::SampleIndex tier_two_decision_ = 0;        // detect_lock_

    // The listening watch, engine::load_clock_ns at which it lapses. Written
    // on the loop thread by a detections call that asked, read on the sigid
    // lane. See listenForSpeech in the schema.
    std::atomic<std::uint64_t> speech_wanted_until_ns_{0};

    // Turns tracks that end into capture annotations, built and dropped with
    // the detector and fed once per decision on the sigid lane. Only as live
    // as the detector is: the detector is built on a client's first
    // detections call, so a server nobody has asked for detections annotates
    // nothing. On an engine without EngineConfig::capture the engine drops
    // what this sends.
    std::optional<capture::TrackAnnotator> annotator_;  // detect_lock_

    // Turns decoded identifiers into capture annotations. Built on the first
    // message after capture starts, at that stream's rate, and dropped with
    // the stream. Its own lock and never detect_lock_: decode lanes feed it
    // with a route lock held, and the order is route lock, then this, then
    // the engine's capture lock inside add_capture_annotation. Nothing that
    // holds this takes detect_lock_ or a route lock.
    std::mutex decode_annotator_lock_;
    std::optional<capture::DecodeAnnotator> decode_annotator_;  // decode_annotator_lock_
    double decode_annotator_rate_ = 0.0;                        // decode_annotator_lock_

    // The front end's verdict, and the decision it was last taken at.
    //
    // Under detect_lock_ with the detector because it reads the detector's
    // own arrays and has no state of its own that is worth a second lock. It
    // lives for the same span the detector does and is reset with it: after
    // a retune every segment is looking at a different piece of spectrum, so
    // the window's history is a measurement of somewhere else.
    //
    // last_front_end_decision_ is what keeps the monitor on the DECISION
    // rate rather than the frame rate. noise_floor() only moves when the
    // detector decides, so observing per frame would feed the regression
    // thirty copies of the same point and make its window a thirtieth as
    // long as it reads.
    detect::FrontEndMonitor front_end_;                    // detect_lock_
    dsp::SampleIndex last_front_end_decision_ = 0;         // detect_lock_
    bool have_front_end_decision_ = false;                 // detect_lock_

    // Why detection stopped, empty while it has not. See the note at the top:
    // a detector that refuses a frame must not fail the sink, so the reason
    // is kept here and reported to the next caller instead.
    std::string detector_fault_;  // detect_lock_

    // The detection threshold an operator set over the wire, empty until one
    // has. It outlives the detector on purpose: a retune, a new calibration and
    // a source close all throw the detector away because its tracks describe a
    // band it is no longer looking at, and the threshold describes nothing
    // about the band. It is the operator's statement of how far above the noise
    // a signal has to stand. Until 2026-09-23 ensure_detector built every
    // detector at DetectorConfig's default, so each tune put the threshold
    // back to 6 dB for every client, with the slider still showing the value
    // the operator had chosen.
    std::optional<double> detection_threshold_db_;  // detect_lock_

    // The detector's baseband-offset memory (detect::SpurBook), copied out at
    // each decision and handed to the next detector, for the same reason the
    // threshold outlives it: a retune throws the detector away, and seeing a
    // carrier keep its offset across a retune is what the memory is for.
    detect::SpurBook spur_book_;  // detect_lock_

    // THE SIGID LANE, which is where the detector and tier two run.
    //
    // Until 2026-09-23 on_frame fed the detector itself, on the engine's
    // completion thread, under detect_lock_, so every frame's detection and
    // every tier-two step stood between one GPU frame being retired and the
    // next, and a detections poll on the loop thread waited for the lock
    // behind them. Now on_frame copies the frame into a slot and returns, and
    // this lane consumes it on a thread of its own at the SigId priority in
    // core/thread_role.h. docs/rpc.md, under Threading, has what that bought.
    //
    // Slots cycle between two rings, completion thread to lane and back, so
    // neither side takes a lock to hand a frame over. A frame that finds no
    // free slot is shed and counted, which is the lane being behind; on an
    // unthrottled Demand source the completion thread waits for one instead,
    // on the graph's own argument that such a source has no clock to lose
    // anything against. detect_generation_ is bumped under detect_lock_
    // whenever the detector is thrown away, and a frame stamped with an older
    // one is dropped unread, so a frame queued before a retune never reaches
    // the detector built after it.
    //
    // THE BUDGET. On a source running on a clock the lane holds itself to
    // ServerOptions::detector_cpu_budget of one core, core/engine/
    // cpu_budget.h: each frame is charged the CPU its consume and tier two
    // took, and a frame that arrives while the bucket is empty is shed.
    std::vector<std::unique_ptr<DetectSlot>> detect_slots_;
    std::unique_ptr<engine::SpscRing<DetectSlot*>> detect_ready_;
    std::unique_ptr<engine::SpscRing<DetectSlot*>> detect_free_;
    std::thread detect_thread_;
    std::atomic<std::uint64_t> detect_signal_{0};
    std::atomic<std::uint64_t> detect_returned_{0};
    std::atomic<bool> detect_stopping_{false};
    std::atomic<std::uint64_t> detect_generation_{0};
    engine::CpuBudget detect_budget_{1.0, 250'000'000};  // the lane's own

    // What a detections poll and a sourceStats read answer from, published
    // by the lane after each decision so neither has to take detect_lock_.
    // The loop thread is the Display class and the lane is SigId, so a loop
    // thread waiting on a lock the lane holds would be waiting on the one
    // thread a busy machine is allowed to leave waiting. The lock here is
    // held for a pointer copy on either side and nothing else.
    struct Published {
        DetectionSnapshot all;
        detect::FrontEndObservation front_end;
        std::string fault;
    };
    std::mutex published_lock_;
    std::shared_ptr<const Published> published_;  // published_lock_
    dsp::SampleIndex published_decision_ = 0;     // detect_lock_

    // THE DECODE LANES, core/rpc/decode_lane.h. Every event decoder, every
    // P25 voice stream and every RDS decode runs on one of these rather than
    // in its sink on the completion thread. Each route is pinned to one when
    // it is made, round robin, so its chunks are decoded in order.
    //
    // Until 2026-09-23 all three ran inside their sinks on the completion
    // thread, and the comments on RdsRoute, DecodeRoute, AudioRoute,
    // decode_rds_chunk, on_decoded_chunk and on_audio_chunk named that
    // thread as the one doing the work. They name the lane now. A receiver's
    // own audio, which is a copy into a queue, stays on the completion
    // thread, where it costs less than the hand-off would.
    //
    // Shared with the sink callables for the reason every route is: a sink
    // can be called once more after it comes off, and must find a lane that
    // says it has stopped rather than one that has been freed.
    std::vector<std::shared_ptr<DecodeLane>> lanes_;
    std::uint32_t next_lane_ = 0;  // loop thread only

    // THE EVENT LANES, as many as lanes_, at ThreadClass::Display. Every
    // event decoder on subscribeDecoded and subscribeWidebandDecoded runs on
    // one of these; P25 voice, RDS and the transcription tap stay on lanes_.
    //
    // Split on 2026-11-04 after the receiver window's auto, which attaches
    // every decoder that reads the mode at once (eight on nfm), chopped the
    // audio for a few seconds. The decoders build on their first chunk, the
    // queue fills behind them, and the lanes then caught up flat out at
    // above normal priority, ahead of the RPC loop that sends every client
    // its audio. A text decoder that falls behind costs a late line; the
    // audio it held up cost a hole the listener hears. At normal priority an
    // event lane shares the processor with the loop rather than preempting
    // it, and the voice lanes no longer queue behind text decoding.
    std::vector<std::shared_ptr<DecodeLane>> event_lanes_;
    std::uint32_t next_event_lane_ = 0;  // loop thread only

    // The lane a new route is pinned to. Loop thread.
    [[nodiscard]] std::shared_ptr<DecodeLane> pick_lane() {
        if (lanes_.empty()) {
            return nullptr;
        }
        return lanes_[next_lane_++ % lanes_.size()];
    }

    // The event lane a new decoder route is pinned to. Loop thread.
    [[nodiscard]] std::shared_ptr<DecodeLane> pick_event_lane() {
        if (event_lanes_.empty()) {
            return pick_lane();
        }
        return event_lanes_[next_event_lane_++ % event_lanes_.size()];
    }

    std::atomic<std::uint16_t> port_{0};
    std::atomic<std::uint64_t> frames_sent_{0};
    std::atomic<std::uint64_t> frames_dropped_{0};

    // ServerLoad's counters. Written by whichever thread does the work and
    // read by load(); relaxed throughout, since nothing is published through
    // them.
    //
    // SHARED, AND THE SECOND OWNER IS NAMED: the audio, RDS and decoder sink
    // callables capture it, and a callable outlives this server whenever a
    // dispatch was in flight when its sink came off, which is the same
    // argument that makes every route here co-owned by its sink.
    struct LoadCounters {
        std::atomic<std::uint64_t> detector_frames{0};
        std::atomic<std::uint64_t> detector_frames_shed{0};
        std::atomic<std::uint64_t> detector_ns{0};
        std::atomic<std::uint64_t> detector_max_ns{0};
        std::atomic<std::uint64_t> tier_two_ns{0};
        std::atomic<std::uint64_t> detect_poll_wait_ns{0};
        std::atomic<std::uint64_t> detect_polls{0};
        std::atomic<std::uint64_t> decode_chunks{0};
        std::atomic<std::uint64_t> decode_ns{0};
        std::atomic<std::uint64_t> voice_chunks{0};
        std::atomic<std::uint64_t> voice_ns{0};
        std::atomic<std::uint64_t> rds_ns{0};
        std::atomic<std::uint64_t> audio_ns{0};
    };
    std::shared_ptr<LoadCounters> load_ = std::make_shared<LoadCounters>();

    // What the completion thread needs to know about the loop thread's
    // subscriptions without taking a lock to find it out.
    //
    // stride is the gcd of every subscription's everyNth. A frame whose
    // sequence it does not divide is one no subscription wanted, so the sink
    // can drop it before paying for the copy, which is the point of everyNth.
    // A frame it does divide may still be skipped per subscription later.
    std::atomic<std::uint32_t> subscribers_{0};
    std::atomic<std::uint32_t> stride_{1};

    // Set on the loop thread before create() returns and read afterwards. The
    // future handshake in start() is the happens-before for both.
    kj::Own<const kj::Executor> executor_;
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> shutdown_;

    std::mutex frame_lock_;
    std::unique_ptr<FrameCopy> pending_;
    std::vector<std::unique_ptr<FrameCopy>> spare_;
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> wakeup_;

    // One pending slot per receiver, under frame_lock_ and woken by the same
    // fulfiller, so a burst across several receivers rings the bell once and
    // pump() drains all of them.
    //
    // Per receiver and not one shared slot: two receivers produce frames on
    // the same completion thread one after the other, and a single slot would
    // make each one throw the other away rather than the previous frame of
    // its own. Newest wins WITHIN a receiver, which is the waterfall rule,
    // and never between receivers.
    std::map<std::uint32_t, std::unique_ptr<PassbandCopy>> passband_pending_;
    std::vector<std::unique_ptr<PassbandCopy>> passband_spare_;

    // Receivers this server has a passband sink installed on, so the last
    // subscriber leaving can take it off again and free the device buffers.
    // Loop thread only.
    std::map<std::uint32_t, std::uint32_t> passband_sinks_;

    // Loop thread only.
    std::vector<std::shared_ptr<Subscription>> subscriptions_;
    std::vector<std::shared_ptr<PassbandNode>> passband_nodes_;

    // One route per receiver that has at least one audio subscriber. The map
    // is the loop thread's; each route's node list is shared with the thread
    // its audio arrives on under that route's own lock.
    //
    // No spare-buffer pool here, unlike the two display streams. A chunk's
    // buffer belongs to the subscription that queued it, because two
    // subscribers on one receiver hold different numbers of chunks for
    // different lengths of time and a shared pool would be a queue with the
    // accounting hidden in it.
    std::map<std::uint32_t, std::shared_ptr<AudioRoute>> audio_routes_;

    // One decoder per receiver a client has asked about, keyed the same way
    // and owned the same way: the map is the loop thread's and each route's
    // contents are shared with its decode lane under that route's own lock.
    //
    // Not pruned on its own. A receiver removed while a decoder was running
    // leaves its entry here until somebody polls it or removes it through
    // this session, which is the same residual Engine::attach_audio_sink
    // documents for its fan-out map and is bounded by the same thing: ids
    // are monotonic and never reused, so a stale entry can only be reached
    // by a caller naming an id it removed itself.
    std::map<std::uint32_t, std::shared_ptr<RdsRoute>> rds_routes_;

    // The receivers open_rds made, by id. Loop thread.
    std::set<std::uint32_t> rds_companions_;

    // Loop thread only. Who created each receiver this server added, and the
    // counter the numbers come from. Counted from one so that zero can mean
    // "no session", and never reused for the life of the server, on the
    // ground receiver ids are never reused: a number that came back would
    // make a stale comparison look current.
    //
    // Pruned by after_vrx_removed and by release_source_state. A receiver the
    // engine removed on its own, which a front-end retune does to one it can
    // no longer reach, leaves its entry here until its session ends and the
    // removal is attempted, refused by the engine, and dropped. Ids are never
    // reused, so the stale entry cannot be mistaken for a live receiver.
    std::uint64_t next_session_ = 1;
    std::map<std::uint32_t, VrxOwner> vrx_owners_;

    // See Lease. last_taken_by_ is the holder that last took the lease over,
    // which an evicted session's refusal names.
    std::optional<Lease> lease_;
    std::string last_taken_by_;
    Connections* connections_ = nullptr;
    kj::Timer* timer_ = nullptr;

    // One route per decoder per receiver with at least one subscriber, keyed
    // by the receiver and the decoder's registry name. The map is the loop
    // thread's; each route's contents are shared with its decode lane under
    // that route's own lock, as rds_routes_ are.
    std::map<std::pair<std::uint32_t, std::string>, std::shared_ptr<DecodeRoute>>
        decode_routes_;
    std::uint32_t next_wideband_route_ = 0;

    // The receiver routes' fan-outs, keyed by receiver and lane. Loop thread.
    std::map<std::pair<std::uint32_t, const DecodeLane*>, std::shared_ptr<DecodeFanout>>
        decode_fanouts_;

    // Speech to text. The transcriber is made in start() when the options
    // carry a way to prepare a recogniser, and destroyed in stop() after
    // every tap has been taken off; null is a server that does not
    // transcribe. The switch, the per-receiver choices, the taps and the
    // subscribers are loop-thread state. transcript_pending_ is the hand-off
    // from the recogniser's thread to the loop, under transcript_lock_.
    std::unique_ptr<transcribe::Transcriber> transcriber_;
    bool transcription_on_ = false;
    std::map<std::uint32_t, TranscribeChoice> transcribe_choices_;
    std::map<std::uint32_t, std::shared_ptr<TranscriptTap>> transcript_taps_;
    std::vector<std::shared_ptr<TranscriptNode>> transcript_nodes_;
    std::uint64_t transcript_reconciled_ns_ = 0;
    std::mutex transcript_lock_;
    std::deque<transcribe::Transcript> transcript_pending_;
    std::uint64_t transcript_pending_dropped_ = 0;

    // Receiver event subscribers. Loop thread only, and every event they are
    // sent is raised on the loop thread too, so there is no hand-off and no
    // lock: the hooks queue onto the nodes directly.
    std::vector<std::shared_ptr<VrxEventNode>> vrx_event_nodes_;
    void enqueue_vrx_event(const std::shared_ptr<VrxEventNode>& node,
                           std::shared_ptr<const VrxEventItem> item);
    void pump_vrx_events(const std::shared_ptr<VrxEventNode>& node);

    // Loop thread. See the definitions.
    [[nodiscard]] Expected<std::shared_ptr<AudioRoute>> ensure_audio_route(
        engine::VrxId vrx, const engine::VrxStatus& status);
    void retire_audio_route(engine::VrxId vrx);
    [[nodiscard]] Status attach_tap(engine::VrxId vrx, const engine::VrxStatus& status,
                                    transcribe::SegmentBy by);
    void detach_tap(engine::VrxId vrx, bool flush);
    void place_tap(TranscriptTap& tap, const engine::VrxStatus& status) const;
    void reconcile_transcripts();
    void drain_transcripts();
    void pump_transcript(const std::shared_ptr<TranscriptNode>& node);
    void on_transcript(transcribe::Transcript transcript);

    // Any thread that holds the tap's lock.
    void feed_voice_tap(AudioRoute& route, const engine::AudioChunk& chunk,
                        std::uint32_t voice_rate);
    void hand_over(TranscriptTap& tap);

    kj::TaskSet* sends_ = nullptr;
};

class PassbandSubscriptionImpl final : public schema::PassbandSubscription::Server {
public:
    PassbandSubscriptionImpl(ServerImpl& owner, std::shared_ptr<PassbandNode> node)
        : owner_(owner), node_(std::move(node)) {}

    PassbandSubscriptionImpl(const PassbandSubscriptionImpl&) = delete;
    PassbandSubscriptionImpl& operator=(const PassbandSubscriptionImpl&) = delete;

    // Not an override, for the reason SubscriptionImpl's destructor gives:
    // capnp::Capability::Server has no virtual destructor.
    ~PassbandSubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_passband(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<PassbandNode> node_;
};

class AudioSubscriptionImpl final : public schema::AudioSubscription::Server {
public:
    AudioSubscriptionImpl(ServerImpl& owner, std::shared_ptr<AudioNode> node)
        : owner_(owner), node_(std::move(node)) {}

    AudioSubscriptionImpl(const AudioSubscriptionImpl&) = delete;
    AudioSubscriptionImpl& operator=(const AudioSubscriptionImpl&) = delete;

    // Not an override, for the reason SubscriptionImpl's destructor gives:
    // capnp::Capability::Server has no virtual destructor. This is what makes
    // a client that drops the capability without cancelling end the
    // subscription anyway, which is the case a client that crashed relies on.
    ~AudioSubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

    kj::Promise<void> stats(StatsContext context) override {
        if (node_ == nullptr) {
            return to_exception(Error{"this audio subscription has been cancelled, so it has "
                                      "no counters left to report"});
        }

        // ENDED IS NOT CANCELLED AND THE NULL CHECK ABOVE DOES NOT COVER IT
        //
        // end() is what clears node_, and it runs for a cancel and for the
        // destructor. A subscription the SERVER ended leaves node_ set and
        // the node frozen at its last counts. Answering from it reports a
        // healthy subscription on a stream that stopped.
        //
        // THERE ARE TWO WAYS THE SERVER ENDS ONE, AND THIS USED TO NAME
        // ONE OF THEM. The paragraph read "which is the receiver being
        // removed out from under it" and the refusal below said "ended by
        // the engine ... AudioReceiver::ended carried the reason". The
        // other way is a chunk call this receiver failed, which pump_audio
        // cancels the node for, and until 2026-09-20 that path sent no
        // ended() at all: the client was told nothing, and then told by
        // this refusal that the engine had done it. The engine had no part
        // in it. pump_audio sends ended() with the call's own failure now,
        // and the wording here no longer attributes anything it cannot
        // know.
        //
        // core/rpc/client.h's client drops its capability the moment ended()
        // arrives, so it never reaches this line. The guard is here because
        // the schema is the contract and any client may hold a capability
        // across an ended.
        if (node_->cancelled) {
            return to_exception(
                Error{"this audio subscription was ended by the server rather than cancelled "
                      "by this client, so its counters are frozen at whatever the stream "
                      "stopped on. AudioReceiver::ended carried the reason, which is either "
                      "the receiver being removed or a chunk call this receiver failed"});
        }

        auto out = context.getResults().initStats();
        const std::scoped_lock held(node_->lock);
        out.setFramesSent(node_->frames_sent);
        out.setFramesDropped(node_->frames_dropped);
        out.setDropEvents(node_->drop_events);
        out.setBacklogFrames(node_->queued_frames);
        out.setBufferFrames(node_->buffer_frames);
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_audio(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<AudioNode> node_;
};

class DecodedSubscriptionImpl final : public schema::DecodedSubscription::Server {
public:
    DecodedSubscriptionImpl(ServerImpl& owner, std::shared_ptr<DecodedNode> node)
        : owner_(owner), node_(std::move(node)) {}

    DecodedSubscriptionImpl(const DecodedSubscriptionImpl&) = delete;
    DecodedSubscriptionImpl& operator=(const DecodedSubscriptionImpl&) = delete;

    // Not an override, for the reason SubscriptionImpl's destructor gives.
    // This is what makes a client that drops the capability, or dies, end the
    // subscription and, with the last one, the decoder.
    ~DecodedSubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

    kj::Promise<void> stats(StatsContext context) override {
        if (node_ == nullptr) {
            return to_exception(Error{"this decoded-message subscription has been cancelled, "
                                      "so it has no counters left to report"});
        }
        // Ended by the server and not cancelled, on AudioSubscriptionImpl's
        // argument: answering would report a healthy stream on one that has
        // stopped.
        if (node_->cancelled) {
            return to_exception(Error{
                "this decoded-message subscription was ended by the server rather than "
                "cancelled by this client, so its counters are frozen. DecodedReceiver::ended "
                "carried the reason"});
        }
        auto taken = owner_.decoded_stats(*node_);
        if (!taken) {
            return to_exception(taken.error());
        }
        auto out = context.getResults().initStats();
        out.setMessagesSent(taken->messages_sent);
        out.setMessagesDropped(taken->messages_dropped);
        out.setBacklog(taken->backlog);
        out.setChunksDiscarded(taken->chunks_discarded);
        out.setSampleRate(taken->sample_rate);
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_decoded(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<DecodedNode> node_;
};

class TranscriptSubscriptionImpl final : public schema::TranscriptSubscription::Server {
public:
    TranscriptSubscriptionImpl(ServerImpl& owner, std::shared_ptr<TranscriptNode> node)
        : owner_(owner), node_(std::move(node)) {}

    TranscriptSubscriptionImpl(const TranscriptSubscriptionImpl&) = delete;
    TranscriptSubscriptionImpl& operator=(const TranscriptSubscriptionImpl&) = delete;

    // Not an override, for the reason SubscriptionImpl's destructor gives.
    ~TranscriptSubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_transcript_node(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<TranscriptNode> node_;
};

class VrxEventSubscriptionImpl final : public schema::VrxEventSubscription::Server {
public:
    VrxEventSubscriptionImpl(ServerImpl& owner, std::shared_ptr<VrxEventNode> node)
        : owner_(owner), node_(std::move(node)) {}

    VrxEventSubscriptionImpl(const VrxEventSubscriptionImpl&) = delete;
    VrxEventSubscriptionImpl& operator=(const VrxEventSubscriptionImpl&) = delete;

    // Not an override, for the reason SubscriptionImpl's destructor gives.
    ~VrxEventSubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_vrx_event_node(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<VrxEventNode> node_;
};

class SubscriptionImpl final : public schema::SpectrumSubscription::Server {
public:
    SubscriptionImpl(ServerImpl& owner, std::shared_ptr<Subscription> node)
        : owner_(owner), node_(std::move(node)) {}

    SubscriptionImpl(const SubscriptionImpl&) = delete;
    SubscriptionImpl& operator=(const SubscriptionImpl&) = delete;

    // Dropping the capability ends the subscription, which is what the schema
    // promises and what a client that crashed relies on. Not an override:
    // capnp::Capability::Server has no virtual destructor, because kj::Own
    // disposes through the concrete type it was created with.
    ~SubscriptionImpl() { end(); }

    kj::Promise<void> cancel(CancelContext) override {
        end();
        return kj::READY_NOW;
    }

private:
    void end() {
        if (node_ == nullptr) {
            return;
        }
        owner_.end_subscription(node_);
        node_.reset();
    }

    ServerImpl& owner_;
    std::shared_ptr<Subscription> node_;
};

// Which decoder a subscription to `id` gets, and whether it can run there:
// the receiver's mode, the decoder's input and a raw tap's rate, each refused
// in words naming both sides. For subscribeDecoded and for a plugin's
// subscribe_decoded, which must refuse exactly the same things.
[[nodiscard]] Expected<const DecoderSpec*> resolve_decoder(engine::Engine& owner,
                                                           engine::VrxId id,
                                                           const engine::VrxStatus& status,
                                                           std::string_view asked) {
    const engine::Demod mode = status.params.demod;

    // Empty means the decoder named after the receiver's mode. Resolved
    // here rather than on the client, which does not know which modes
    // have a decoder, and answered back in decoderResolved so the client
    // can say which one ran.
    const DecoderSpec* spec =
        find_decoder(asked.empty() ? std::string_view(engine::demod_name(mode)) : asked);
    if (spec == nullptr) {
        if (asked.empty()) {
            // A usb or nfm receiver has no decoder named after its mode
            // and may well have several that read it, and naming those
            // is the answer the operator was looking for.
            const std::string readers = decoders_reading(engine::demod_name(mode));
            if (!readers.empty()) {
                return fail(std::format(
                    "receiver {} is {} and no decoder is named after that mode, so there is "
                    "nothing to attach by default: a {} receiver can carry more than one "
                    "protocol. Name one; the decoders that read {} audio are {}",
                    id.value, engine::demod_name(mode), engine::demod_name(mode),
                    engine::demod_name(mode), readers));
            }
            return fail(std::format(
                "receiver {} is {} and no decoder is named after that mode, so there is "
                "nothing to attach by default. Name one; this engine has {}",
                id.value, engine::demod_name(mode), decoder_names()));
        }
        return fail(std::format(
            "this engine has no decoder named '{}'. It has {}", asked, decoder_names()));
    }

    // The modes an audio decoder reads, asked before the input check
    // below because it is the more specific answer: RTTY on a wfm
    // receiver and RTTY on a raw tap are both refused here, naming the
    // sideband the decoder needs, rather than one of them being told only
    // that a complex tap has no audio.
    if (!decoder_accepts(*spec, engine::demod_name(mode))) {
        return fail(std::format(
            "the {} decoder reads {} and receiver {} is {}. Add a receiver in {} on the "
            "signal",
            spec->name, decoder_needs_text(*spec), id.value, engine::demod_name(mode),
            decoder_modes_text(*spec)));
    }

    // The input the decoder reads against what the receiver gives. Checked
    // here, in words naming both, because the alternative is a decoder
    // fed the wrong shape and a stream that ends one chunk later with a
    // sentence about channel counts.
    const bool complex_tap = engine::is_complex_tap(mode);
    if (spec->input == DecoderInput::ComplexBaseband && !complex_tap) {
        return fail(std::format(
            "the {} decoder reads complex baseband and receiver {} is {}, which produces "
            "audio. Add a receiver in a complex tap mode, raw or {}, on the signal",
            spec->name, id.value, engine::demod_name(mode), spec->name));
    }
    if (spec->input == DecoderInput::RealAudio && complex_tap) {
        return fail(std::format(
            "the {} decoder reads audio and receiver {} is {}, a complex tap that produces "
            "none",
            spec->name, id.value, engine::demod_name(mode)));
    }

    // A raw tap runs at the grid's channel rate, which is known now, so
    // one too fast for a complex decoder is refused here, in the words
    // its adapter would use one chunk later. decoders_detail::
    // kRawTapRateCap has the measurement behind the limit.
    if (mode == engine::Demod::Raw && spec->input == DecoderInput::ComplexBaseband) {
        if (auto allowed = decoders_detail::raw_tap_allowed(
                spec->name, engine::demod_name(mode), owner.info().channel_rate);
            !allowed) {
            return std::unexpected(allowed.error());
        }
    }

    if (spec->wideband_rate != 0) {
        return fail(std::format(
            "the {} decoder reads the source's own stream, not a receiver: its signal is "
            "wider than any receiver channel. Attach it with subscribeWidebandDecoded, "
            "giving its offset from the source's centre",
            spec->name));
    }
    return spec;
}

class SessionImpl final : public schema::Session::Server {
public:
    SessionImpl(ServerImpl& owner, bool observe)
        : owner_(owner), id_(owner.open_session()), observe_(observe) {}

    [[nodiscard]] std::uint64_t id() const { return id_; }

    // THE LEASE IS CHECKED HERE, ONCE, AND NOT IN EVERY METHOD, for the reason
    // the schema gives against a login test on Session: the next method added
    // would have to remember it. An observer reaches the three calls the spec
    // allows it and nothing else; a claimer evicted by a takeover reaches
    // nothing, in the moment between the takeover and its connection closing.
    DispatchCallResult dispatchCall(std::uint64_t interfaceId, std::uint16_t methodId,
                                    capnp::CallContext<capnp::AnyPointer, capnp::AnyPointer>
                                        context) override {
        if (interfaceId == capnp::typeId<schema::Session>()) {
            constexpr std::uint16_t kInfo = 0;
            constexpr std::uint16_t kListSources = 2;
            constexpr std::uint16_t kLeaseStatus = 50;
            const bool always = methodId == kLeaseStatus;
            if (observe_ && !always && methodId != kInfo && methodId != kListSources) {
                return {to_exception(Error{"observing only: this session logged in with "
                                           "observe, which may call info, listSources and "
                                           "leaseStatus"}),
                        false};
            }
            if (!observe_ && !always && !owner_.holds_lease(id_)) {
                return {to_exception(Error{std::format(
                            "the engine was taken over by {}, and this session no longer "
                            "holds it",
                            owner_.last_taken_by())}),
                        false};
            }
        }
        return schema::Session::Server::dispatchCall(interfaceId, methodId, context);
    }

    kj::Promise<void> leaseStatus(LeaseStatusContext context) override {
        auto results = context.getResults();
        const auto& lease = owner_.lease();
        results.setHeld(lease.has_value());
        if (lease) {
            results.setHolder(kj::StringPtr(lease->holder.c_str()));
            results.setSince(kj::StringPtr(lease->since.c_str()));
        }
        return kj::READY_NOW;
    }

    SessionImpl(const SessionImpl&) = delete;
    SessionImpl& operator=(const SessionImpl&) = delete;

    // THE LEASE'S END, and this destructor is the whole of how a session's
    // leaving reaches it. Not an override, for the reason SubscriptionImpl's
    // destructor gives: capnp::Capability::Server has no virtual destructor,
    // and kj::heap disposes through this concrete type.
    //
    // It runs on the loop thread for every way a session can end: the client
    // dropping the capability, the connection closing cleanly, the connection
    // dying with the process at the other end, and the server itself stopping,
    // which tears down every connection it holds. ServerImpl::end_session has
    // what is removed and what is not.
    ~SessionImpl() { owner_.end_session(id_); }

    kj::Promise<void> info(InfoContext context) override {
        // Two reads and not one. info() is what the engine settled on when
        // it opened the source and is fixed for the run; source_pacing() is
        // measured now, and realtimeFactor is the whole reason this call is
        // worth polling more than once.
        write_engine_info(context.getResults().initInfo(), owner_.engine().info(),
                          owner_.engine().source_pacing());
        return kj::READY_NOW;
    }

    kj::Promise<void> running(RunningContext context) override {
        context.getResults().setRunning(owner_.engine().running());
        return kj::READY_NOW;
    }

    kj::Promise<void> listSources(ListSourcesContext context) override {
        // The listing is computed on the worker thread and written here. The
        // continuation runs on the loop thread, which is the only thread
        // allowed to touch this context. See the note at the top of the file
        // for why the enumeration itself is not allowed to run on it.
        // The server and not this session: the server outlives every listing,
        // since stop() rejects the queued ones before it goes.
        auto& owner = owner_;
        return owner_.list_sources().then([&owner, context](SourceListing&& described) mutable {
            // THE ROW FOR THE DEVICE THIS ENGINE HAS OPEN comes from what the
            // open already learned, as sourceInfo does, and not from the probe.
            // The probe runs in this process, shares its device lock, and is
            // refused at rtlsdr_open by this engine's own stream, which read as
            // "held by another program" about the radio that had just opened.
            // Here on the loop thread because the open source is the loop's:
            // openSource and closeSource change it on this thread.
            if (owner.engine().has_source()) {
                const source::SourceCapabilities& open = owner.engine().source_capabilities();
                for (source::SourceCapabilities& row : described) {
                    if (!row.available() && source::is_listing_of(row, open)) {
                        row = source::listing_of_open(row, open);
                    }
                }
            }

            // A backend that could not be opened reports itself in
            // `unavailable` rather than failing the listing, and that has to
            // survive to the wire: a dongle held by another process must not
            // be able to hide the file and synthetic backends, which are what
            // somebody reaches for when the radio is busy.
            auto sources =
                context.getResults().initSources(static_cast<unsigned>(described.size()));
            for (unsigned i = 0; i < sources.size(); ++i) {
                write_source_descriptor(sources[i], described[i]);
            }
        });
    }

    kj::Promise<void> sourceStats(SourceStatsContext context) override {
        auto out = context.getResults().initStats();
        write_source_stats(out, owner_.engine().source_stats(), owner_.front_end(),
                           owner_.engine().graph_conditions());
        if (const auto capture = owner_.engine().capture_stats(); capture.has_value()) {
            out.setCaptureOn(true);
            out.setCaptureSegmentsWritten(capture->segments_written);
            out.setCaptureBytesWritten(capture->bytes_written);
            out.setCaptureBlocksDropped(capture->blocks_dropped);
            out.setCaptureSegmentsDeleted(capture->segments_deleted);
            out.setCaptureRetainedBytes(capture->retained_bytes);
            out.setCaptureLastError(capture->last_error.c_str());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> addVrx(AddVrxContext context) override {
        auto request = context.getParams();
        auto params = read_vrx_params(request.getParams());
        if (!params) {
            return to_exception(params.error());
        }
        auto id = owner_.engine().add_vrx(*params);
        if (!id) {
            return to_exception(id.error());
        }

        // Recorded before the answer goes out and on the same thread that
        // will run this session's destructor, so there is no interleaving in
        // which the receiver exists, the session ends, and nothing knew whose
        // it was.
        owner_.record_vrx(*id, id_, request.getKeep(), true);
        context.getResults().setId(id->value);
        return kj::READY_NOW;
    }

    kj::Promise<void> removeVrx(RemoveVrxContext context) override {
        auto id = to_vrx_id(context.getParams().getId());
        if (!id) {
            return to_exception(id.error());
        }
        if (auto removed = owner_.engine().remove_vrx(*id); !removed) {
            return to_exception(removed.error());
        }

        // After the removal and not before: a removal that failed leaves the
        // receiver running and its subscribers listening to it.
        owner_.after_vrx_removed(*id, "the receiver was removed");
        return kj::READY_NOW;
    }

    kj::Promise<void> setVrxParams(SetVrxParamsContext context) override {
        auto request = context.getParams();
        auto id = to_vrx_id(request.getId());
        if (!id) {
            return to_exception(id.error());
        }
        auto params = read_vrx_params(request.getParams());
        if (!params) {
            return to_exception(params.error());
        }
        if (auto applied = owner_.engine().set_vrx_params(*id, *params); !applied) {
            return to_exception(applied.error());
        }

        // After the retune and only if it took. A receiver that moved is
        // pointed at a different transmitter, and PS, RadioText, the AF list
        // and the PI are that station's rather than this one's: keeping them
        // would assemble one station's text over another's, character by
        // character, with the A/B flag saying nothing changed.
        //
        // Every retune and not only one that moved the centre. The engine
        // takes a whole VrxParams and this server cannot tell "the same
        // frequency, a wider filter" from "a hundred kilohertz away" without
        // keeping its own copy of what was there, and a copy that went stale
        // would keep the wrong station's text at the one moment it matters.
        // A client that retunes without meaning to pays a reacquisition.
        //
        // The call above only QUEUED the retune, so this clears the decoder
        // AND fences the sample path against the frames the old tuning
        // already produced. reset_rds_for_vrx has why the clearing alone was
        // not enough.
        //
        // The status is read HERE and AFTER the retune, which is the whole
        // of the fence: VrxStatus::tuning_epoch is the epoch this
        // receiver's chunks will carry once the graph has applied
        // everything queued for it, so it is the number the decoder waits
        // to see. Reading it before the retune would fence against the
        // tuning being left.
        if (auto after = owner_.after_vrx_retuned(*id, *params); !after) {
            return to_exception(after.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> vrxStatus(VrxStatusContext context) override {
        auto id = to_vrx_id(context.getParams().getId());
        if (!id) {
            return to_exception(id.error());
        }
        auto status = owner_.engine().vrx_status(*id);
        if (!status) {
            return to_exception(status.error());
        }
        // The engine's half and the server's, which convert.cpp cannot write
        // because the engine does not know sessions exist. One function for
        // this and for VrxEvent.status, so the two answers cannot drift.
        owner_.write_owned_vrx_status(context.getResults().initStatus(), *status,
                                      owner_.owner_of(*id), owner_.transcribe_choice(*id),
                                      owner_.transcribing(*id), id_);
        return kj::READY_NOW;
    }

    kj::Promise<void> vrxIds(VrxIdsContext context) override {
        // Not the RDS companions open_rds makes: no client created them, none
        // can usefully act on one, and a client that reconciles the list
        // against its own would take one for a receiver it lost track of.
        std::vector<engine::VrxId> ids;
        for (const engine::VrxId id : owner_.engine().vrx_ids()) {
            if (!owner_.is_rds_companion(id)) {
                ids.push_back(id);
            }
        }
        auto out = context.getResults().initIds(static_cast<unsigned>(ids.size()));
        for (unsigned i = 0; i < out.size(); ++i) {
            out.set(i, ids[i].value);
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeSpectrum(SubscribeSpectrumContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeSpectrum needs a receiver capability, and this "
                                      "request carried a null pointer in its place"});
        }

        // Refused with the engine's own words rather than by handing back a
        // subscription that can never produce a frame. An engine built with
        // EngineConfig::spectrum_transform at zero has no spectrum stage at
        // all, and that is the message the operator needs to see.
        if (auto ready = owner_.ensure_sink(); !ready) {
            return to_exception(ready.error());
        }

        auto node = std::make_shared<Subscription>(request.getReceiver(),
                                                   std::max(request.getEveryNth(), 1U));

        // The capability is built before the registry entry, so a throw on
        // the way to the client cannot leave a subscription nothing can end.
        schema::SpectrumSubscription::Client handle =
            kj::heap<SubscriptionImpl>(owner_, node);
        owner_.add_subscription(std::move(node));
        context.getResults().setSubscription(kj::mv(handle));
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribePassband(SubscribePassbandContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribePassband needs a receiver capability, and "
                                      "this request carried a null pointer in its place"});
        }

        auto id = to_vrx_id(request.getVrx());
        if (!id) {
            return to_exception(id.error());
        }

        auto node = std::make_shared<PassbandNode>(request.getReceiver(), *id,
                                                   std::max(request.getEveryNth(), 1U));

        // The sink goes on before the capability exists, so a refusal from
        // the engine (no passband stage, a raw tap, no such receiver) comes
        // back as the engine's own sentence rather than as a subscription
        // that can never produce a frame.
        if (auto installed = owner_.add_passband(node); !installed) {
            return to_exception(installed.error());
        }

        schema::PassbandSubscription::Client handle =
            kj::heap<PassbandSubscriptionImpl>(owner_, std::move(node));
        context.getResults().setSubscription(kj::mv(handle));
        return kj::READY_NOW;
    }

    kj::Promise<void> detections(DetectionsContext context) override {
        const double bar = context.getParams().getMinConfidence();
        const double margin_bar = context.getParams().getMinMargin();

        // Refused rather than answered with an empty list, because an empty
        // list is also what a quiet band looks like and the caller would have
        // no way to tell. The schema says why one is unreachable.
        if (!std::isfinite(bar) || bar < 0.0 || bar >= 1.0) {
            return to_exception(Error{std::format(
                "minConfidence was {}, and it has to be from 0 up to but not including 1. A "
                "track's confidence approaches 1 without ever reaching it, so a bar of 1 lists "
                "nothing however strong the signal is",
                bar)});
        }

        // The same rule for the same reason. The margin map approaches one
        // without arriving, so a bar of one is a filter that can only be
        // empty.
        if (!std::isfinite(margin_bar) || margin_bar < 0.0 || margin_bar >= 1.0) {
            return to_exception(Error{std::format(
                "minMargin was {}, and it has to be from 0 up to but not including 1. The "
                "margin map is 1 - 0.5*exp(-(margin - threshold)/6), which approaches 1 "
                "without ever reaching it, so a bar of 1 lists nothing however strong the "
                "signal is",
                margin_bar)});
        }

        if (context.getParams().getListenForSpeech()) {
            owner_.want_speech();
        }
        auto taken = owner_.detections(bar, margin_bar);
        if (!taken) {
            return to_exception(taken.error());
        }

        auto out = context.getResults().initDetections();
        auto rows = out.initDetections(static_cast<unsigned>(taken->tracks.size()));
        for (unsigned i = 0; i < rows.size(); ++i) {
            write_detection(rows[i], taken->tracks[i]);
        }
        out.setDecisions(taken->decisions);
        out.setLastDecision(taken->last_decision);
        out.setTotal(taken->total);
        out.setDetectionThresholdDb(taken->threshold_db);
        out.setDetectorHoldSeconds(taken->hold_seconds);
        out.setNoiseFloorDbfs(taken->noise_floor_dbfs);
        return kj::READY_NOW;
    }

    kj::Promise<void> setDetectionThreshold(SetDetectionThresholdContext context) override {
        if (auto applied = owner_.set_detection_threshold(
                context.getParams().getThresholdDb());
            !applied) {
            return to_exception(applied.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeAudio(SubscribeAudioContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeAudio needs a receiver capability, and this "
                                      "request carried a null pointer in its place"});
        }

        auto id = to_vrx_id(request.getVrx());
        if (!id) {
            return to_exception(id.error());
        }

        // Asked before the sink goes on, and its refusal is the engine's own
        // sentence: "no receiver N is registered" for an id that was never
        // issued or has been removed, and the source-not-open message when
        // there is no graph to ask. Both are what the operator needs to read.
        auto status = owner_.engine().vrx_status(*id);
        if (!status) {
            return to_exception(status.error());
        }

        // A complex tap, refused here rather than by the engine, because the
        // engine would happily install a sink on it. A client playing
        // interleaved I/Q as two-channel PCM plays noise at the wrong speed.
        //
        // BY MODE, because the four taps are not one path. The raw tap is
        // RawTapStage, one coarse channel at the channel rate, tens of times
        // what this design was costed at. The three digital voice modes went
        // through the fine stage on 2026-09-22 and come out mixed to DC and
        // resampled to the rate their decoder was built for, which
        // VrxStatus::demod_rate states; that stream has a reader, which is
        // subscribeDecoded. WHAT THIS REFUSAL USED TO SAY for all four: "is
        // a raw tap ... at the coarse channel rate", which named the wrong
        // path and the wrong rate for three of them.
        //
        // P25 IS SERVED, AND WHAT IT SERVES IS ITS VOICE. Owner decision,
        // 2026-09-23: a digital voice receiver plays the decoded voice in
        // place of its analog audio. The route in add_audio runs P25Phase1
        // and P25Voice in the sink and queues 8000 S/s mono chunks, silent
        // between calls and through an encrypted one. core/rpc/voice_audio.h
        // has the index and the timing.
        //
        // D-STAR AND DMR ARE SERVED THROUGH A VOCODER PLUGIN. Owner decision,
        // 2026-10-02: their voice goes to a loaded plugin that serves the
        // mode, and with none the subscription is silence rather than a
        // refusal. core/rpc/plugin_voice.h. TETRA has no codec here and no
        // route to one, so it is still refused, saying so.
        //
        // WHAT THIS USED TO SAY, until then: "D-STAR and TETRA have no voice
        // codec in this tree, so theirs are still refused, saying so."
        const engine::Demod mode = status->params.demod;
        const bool voice_mode = mode == engine::Demod::P25p1 || mode == engine::Demod::Dstar ||
                                mode == engine::Demod::Dmr;
        if (mode == engine::Demod::Tetra) {
            return to_exception(Error{std::format(
                "receiver {} is {}, which hands out complex baseband at {} S/s for a decoder. "
                "Its voice is not served, because this engine has no {} voice codec, so there "
                "is nothing on it to listen to. subscribeDecoded reads the stream: the {} "
                "decoder is attached to that receiver by passing an empty decoder name",
                id->value, engine::demod_name(mode), status->demod_rate,
                "ACELP", engine::demod_name(mode))});
        }
        if (!engine::produces_audio(mode) && !voice_mode) {
            if (mode == engine::Demod::Raw) {
                return to_exception(Error{std::format(
                    "receiver {} is a raw tap, so there is no audio on it to subscribe to. The "
                    "raw tap is interleaved complex I/Q at the coarse channel rate, {} S/s, "
                    "rather than demodulated audio; an I/Q subscription is a separate method "
                    "that does not exist yet, and serving it through this one is the only "
                    "thing that would make it look like one",
                    id->value, status->placement.channel_rate)});
            }
            return to_exception(Error{std::format(
                "receiver {} is {}, which hands out complex baseband mixed to DC at {} S/s for "
                "a decoder rather than audio, so there is nothing on it to listen to. "
                "subscribeDecoded reads it: the {} decoder is attached to that receiver by "
                "passing an empty decoder name",
                id->value, engine::demod_name(mode), status->demod_rate,
                engine::demod_name(mode))});
        }

        const std::uint32_t granted = grant_audio_buffer_millis(request.getBufferMillis());
        auto node = std::make_shared<AudioNode>(request.getReceiver(), *id, granted);

        // The sink goes on before the capability exists, so a refusal comes
        // back as a sentence rather than as a subscription that can never
        // produce a chunk.
        if (auto installed = owner_.add_audio(node, *status); !installed) {
            return to_exception(installed.error());
        }

        schema::AudioSubscription::Client handle =
            kj::heap<AudioSubscriptionImpl>(owner_, std::move(node));
        context.getResults().setSubscription(kj::mv(handle));
        context.getResults().setBufferMillisGranted(granted);
        return kj::READY_NOW;
    }

    // The two RDS surfaces.
    //
    // BOTH READ THEIR ARGUMENTS AND ANSWER ABOUT THEM, which is the
    // inversion this file used to describe in the other direction. Until
    // 2026-09-20 these were refused before the arguments were looked at, so
    // that a bad receiver id got "the surface is not wired" rather than "no
    // receiver 9 is registered": on a surface that does nothing, the second
    // reads as though a good id would have worked. On a surface that works
    // it is the true answer, and the same sentence that was misleading then
    // is the right one now. subscribeAudio made the same move for the same
    // reason.
    kj::Promise<void> rdsStation(RdsStationContext context) override {
        auto id = to_vrx_id(context.getParams().getVrx());
        if (!id) {
            return to_exception(id.error());
        }

        auto taken = owner_.rds_station(*id);
        if (!taken) {
            return to_exception(taken.error());
        }

        auto out = context.getResults().initStation();

        // The decode struct's own fields first, then the six that are not
        // its own. core/rpc/convert.h has the split and why it is there.
        write_rds_station(out, taken->state, taken->region);

        out.setVrx(id->value);
        out.setRegion(to_schema(taken->region));
        out.setCompositeRate(taken->composite_rate);
        out.setLastGroupSample(taken->last_group_sample);
        out.setTaChangedAt(taken->ta_changed_at);
        out.setFault(taken->fault);
        out.setDiscarding(taken->discarding);
        out.setDiscardedChunks(taken->chunks_discarded);

        auto health = out.initHealth();
        write_rds_bits_status(health, taken->bits);
        health.setSync(to_schema(taken->sync));
        health.setBitsFed(taken->bits_fed);
        health.setGroupsDecoded(taken->groups_decoded);
        health.setBlocksGood(taken->blocks_good);
        health.setBlocksCorrected(taken->blocks_corrected);
        health.setBlocksDropped(taken->blocks_dropped);
        health.setSyncAcquisitions(taken->sync_acquisitions);
        health.setSyncLosses(taken->sync_losses);
        return kj::READY_NOW;
    }

    kj::Promise<void> setSourceCenter(SetSourceCenterContext context) override {
        const std::int64_t wanted = context.getParams().getCenterHz();

        // The engine's call refuses in the SOURCE's own words on a source
        // that cannot retune, and each of the three backends says something
        // different about what to do instead. Nothing is composed here.
        std::vector<std::string> reasons;
        auto landed = owner_.retune_source(wanted, reasons);
        if (!landed) {
            return to_exception(landed.error());
        }

        auto removed = context.getResults().initRemoved(
            static_cast<unsigned int>(landed->removed.size()));
        for (unsigned int i = 0; i < removed.size(); ++i) {
            const engine::RetuneRemoval& gone = landed->removed[i];
            removed[i].setVrx(gone.id.value);
            removed[i].setFrequencyHz(gone.frequency);
            removed[i].setCause(to_schema(gone.cause));
            removed[i].setReason(kj::StringPtr(reasons[i].c_str()));
        }

        context.getResults().setGrantedHz(landed->center);
        return kj::READY_NOW;
    }

    kj::Promise<void> sourceDescriptor(SourceDescriptorContext context) override {
        auto results = context.getResults();

        // No source is a state and not a failure: a client polls through the
        // window between engine start and the first openSource, and a refusal
        // there would have it reporting a fault for an engine that is fine.
        const bool open = owner_.engine().has_source();
        results.setOpen(open);
        if (!open) {
            return kj::READY_NOW;
        }

        // The same writer listSources uses, on the capabilities the engine
        // already holds for the source it opened. No device is touched: this is
        // a read of what open_source already learned, which is the whole
        // difference between this call and listSources.
        write_source_descriptor(results.initSource(), owner_.engine().source_capabilities());
        return kj::READY_NOW;
    }

    kj::Promise<void> calibration(CalibrationContext context) override {
        // No source is a state: the engine answers open = false rather than
        // refusing, and that crosses as it is.
        auto state = owner_.engine().calibration();
        if (!state) {
            return to_exception(state.error());
        }
        write_calibration(context.getResults().initCalibration(), *state);
        return kj::READY_NOW;
    }

    kj::Promise<void> setCalibration(SetCalibrationContext context) override {
        const source::DeviceCalibration wanted =
            read_calibration_settings(context.getParams().getSettings());

        auto before = owner_.engine().calibration();
        owner_.flush_capture_annotations();
        auto state = owner_.engine().set_calibration(wanted);
        if (!state) {
            return to_exception(state.error());
        }

        // A new correction relabels every absolute frequency without moving
        // the radio, so the detector's tracks, each placed against the old
        // centre, go. The decoders stay: every receiver is still on the
        // transmitter it was on. See forget_detector.
        if (!before || before->settings.correction_ppb != state->settings.correction_ppb) {
            owner_.forget_detector();
        }

        write_calibration(context.getResults().initCalibration(), *state);
        return kj::READY_NOW;
    }

    kj::Promise<void> setSourceGain(SetSourceGainContext context) override {
        auto params = context.getParams();
        const capnp::Text::Reader stage = params.getStage();

        // NOT forget_across_retune, which setSourceCenter calls. Gain changes
        // how loud the samples are and not what any frequency means, so the
        // detector's tracks and the decoders' accumulated stations are still
        // about the signals they were about. Dropping them here would throw
        // away an operator's RDS text every time they nudged a slider.
        auto landed = owner_.engine().set_source_gain(
            std::string_view(stage.begin(), stage.size()), params.getDb());
        if (!landed) {
            return to_exception(landed.error());
        }

        context.getResults().setGrantedDb(*landed);
        return kj::READY_NOW;
    }

    kj::Promise<void> setSourceGainAuto(SetSourceGainAutoContext context) override {
        auto params = context.getParams();
        const capnp::Text::Reader stage = params.getStage();

        if (auto applied = owner_.engine().set_source_gain_auto(
                std::string_view(stage.begin(), stage.size()), params.getOn());
            !applied) {
            return to_exception(applied.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> sourceCanRetune(SourceCanRetuneContext context) override {
        const engine::SourceTuning tuning = owner_.engine().source_tuning();
        auto results = context.getResults();
        results.setCanRetune(tuning.can_retune);
        results.setLowHz(tuning.low);
        results.setHighHz(tuning.high);
        return kj::READY_NOW;
    }

    kj::Promise<void> openSource(OpenSourceContext context) override {
        const capnp::Text::Reader uri = context.getParams().getUri();

        // Before the engine, because the engine's own refusal for an empty URI
        // is whatever source::open_source makes of an empty string, and that
        // reads as a parse failure rather than as a caller who sent nothing.
        if (uri.size() == 0) {
            return to_exception(
                Error{"openSource was given an empty URI. listSources hands back the string to "
                      "start from in SourceDescriptor::uri; append the settings an operator "
                      "chose to it rather than composing one from scratch"});
        }

        // A RECORDING OPENED FROM A WINDOW PLAYS AT REALTIME unless its URI
        // says otherwise. Here and not in Engine::open_source, because the
        // engine's command-line source is opened there too and --pace is how
        // that one is paced. source::with_default_file_pace has the reason.
        const std::string paced =
            source::with_default_file_pace(std::string_view(uri.begin(), uri.size()), "1");
        if (auto opened = owner_.open_source(paced); !opened) {
            return to_exception(opened.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> setSourcePace(SetSourcePaceContext context) override {
        auto paced = owner_.engine().set_source_pace(context.getParams().getPace());
        if (!paced) {
            return to_exception(paced.error());
        }
        context.getResults().setPaced(*paced);
        return kj::READY_NOW;
    }

    kj::Promise<void> setSourceLoop(SetSourceLoopContext context) override {
        if (auto set = owner_.engine().set_source_loop(context.getParams().getOn()); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> closeSource(CloseSourceContext context) override {
        // The context is unused and named anyway, because the generated
        // signature requires the parameter and a nameless one would read as
        // an oversight rather than as a call with no results.
        static_cast<void>(context);

        if (auto closed = owner_.close_source(); !closed) {
            return to_exception(closed.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> setRdsRegion(SetRdsRegionContext context) override {
        auto request = context.getParams();

        auto id = to_vrx_id(request.getVrx());
        if (!id) {
            return to_exception(id.error());
        }

        // The region before the receiver, which is the one place in this
        // pair the argument order matters. An ordinal this build cannot name
        // means the caller was built against a newer schema, and answering
        // that with a receiver's problem would send whoever read it to the
        // radio.
        auto region = from_schema(request.getRegion());
        if (!region) {
            return to_exception(region.error());
        }

        if (auto applied = owner_.set_rds_region(*id, *region); !applied) {
            return to_exception(applied.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> decoders(DecodersContext context) override {
        const std::span<const DecoderSpec> registry = decoder_registry();
        auto out = context.getResults().initDecoders(static_cast<unsigned>(registry.size()));
        for (unsigned i = 0; i < out.size(); ++i) {
            write_decoder_info(out[i], registry[i].name, registry[i].input,
                               registry[i].description, registry[i].modes);
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> setTranscription(SetTranscriptionContext context) override {
        if (!owner_.transcription_available()) {
            return to_exception(Error{
                "this engine was started without speech to text, so there is no recogniser to "
                "switch on. revenant-engine provides one; a host that embeds the engine "
                "passes ServerOptions::transcribe_prepare"});
        }
        owner_.set_transcription(context.getParams().getOn());
        owner_.write_transcription_status(context.getResults().initStatus());
        return kj::READY_NOW;
    }

    kj::Promise<void> setImpulseExcision(SetImpulseExcisionContext context) override {
        if (auto set = owner_.engine().set_impulse_excision(context.getParams().getOn()); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> setCombCancel(SetCombCancelContext context) override {
        if (auto set = owner_.engine().set_comb_cancel(context.getParams().getOn()); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> setSpurCancel(SetSpurCancelContext context) override {
        if (auto set = owner_.engine().set_spur_cancel(context.getParams().getOn()); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    // --- Time-shift buffer, Session @42 to @44 ------------------------------

    static void write_timeshift_extent(schema::TimeShiftExtent::Builder out,
                                       const engine::TimeShiftExtent& in) {
        out.setAvailable(in.available);
        out.setOldestNs(in.oldest_ns);
        out.setNewestNs(in.newest_ns);
        out.setSampleRate(in.rate);
        out.setCenter(in.center);
        out.setCapacitySeconds(in.capacity_seconds);
        out.setCapacityBytes(in.capacity_bytes);
        out.setReplaying(in.replaying);
        out.setReplayNs(in.replay_ns);
        out.setReplaySpeed(in.replay_speed);
        auto limits = out.initLimits();
        limits.setSeconds(in.limits.seconds);
        limits.setBudgetBytes(in.limits.budget_bytes);
    }

    kj::Promise<void> timeShift(TimeShiftContext context) override {
        const auto params = context.getParams();
        std::optional<engine::TimeShiftLimits> limits;
        if (params.getSetLimits()) {
            const auto asked = params.getLimits();
            limits = engine::TimeShiftLimits{.seconds = asked.getSeconds(),
                                             .budget_bytes = asked.getBudgetBytes()};
            // A resize ends the replay, and its receivers with it.
            drop_timeshift_receivers("the time-shift buffer was resized");
        }
        auto extent = owner_.engine().timeshift(limits);
        if (!extent) {
            return to_exception(extent.error());
        }
        write_timeshift_extent(context.getResults().initExtent(), *extent);
        return kj::READY_NOW;
    }

    kj::Promise<void> startTimeShiftReplay(StartTimeShiftReplayContext context) override {
        const auto params = context.getParams();
        auto extent =
            owner_.engine().start_timeshift_replay(params.getAtNs(), params.getSpeed());
        if (!extent) {
            return to_exception(extent.error());
        }
        write_timeshift_extent(context.getResults().initExtent(), *extent);
        return kj::READY_NOW;
    }

    kj::Promise<void> stopTimeShiftReplay(StopTimeShiftReplayContext) override {
        drop_timeshift_receivers("the time-shift replay ended");
        if (auto stopped = owner_.engine().stop_timeshift_replay(); !stopped) {
            return to_exception(stopped.error());
        }
        return kj::READY_NOW;
    }

    // Through the ordinary removal, so subscribers, decoders and the owning
    // session hear of each one exactly as if it had been removed by hand.
    void drop_timeshift_receivers(kj::StringPtr reason) {
        for (const engine::VrxId id : owner_.engine().vrx_ids()) {
            if (owner_.engine().is_timeshift_vrx(id) && owner_.engine().remove_vrx(id)) {
                owner_.after_vrx_removed(id, reason);
            }
        }
    }

    kj::Promise<void> captureCatalog(CaptureCatalogContext context) override {
        const auto params = context.getParams();
        return owner_.capture_catalog(params.getFromNs(), params.getToNs())
            .then([context](CaptureCatalog&& answer) mutable {
                write_capture_catalog(context.getResults().initCatalog(), answer);
            });
    }

    kj::Promise<void> captureSearch(CaptureSearchContext context) override {
        const auto query = context.getParams().getQuery();
        return owner_.capture_search(read_capture_query(query), query.getLimit())
            .then([context](CaptureSearchResult&& answer) mutable {
                write_capture_search(context.getResults().initResult(), answer);
            });
    }

    kj::Promise<void> captureOccupancy(CaptureOccupancyContext context) override {
        const auto in = context.getParams().getRequest();
        capture::OccupancyRequest request;
        request.from_ns = in.getFromNs();
        request.to_ns = in.getToNs();
        request.bucket_ns = in.getBucketNs();
        request.freq_low = in.getFreqLow();
        request.freq_high = in.getFreqHigh();
        request.filter = read_capture_query(in.getFilter());
        return owner_.capture_occupancy(std::move(request))
            .then([context](std::vector<CaptureBucket>&& buckets) mutable {
                auto out = context.getResults().initBuckets(static_cast<unsigned>(buckets.size()));
                for (std::size_t i = 0; i < buckets.size(); ++i) {
                    auto row = out[static_cast<unsigned>(i)];
                    row.setStartNs(buckets[i].start_ns);
                    row.setEndNs(buckets[i].end_ns);
                    row.setOccupied(buckets[i].occupied);
                    row.setCaptured(buckets[i].captured);
                    row.setHits(buckets[i].hits);
                }
            });
    }

    kj::Promise<void> setPluginReceivers(SetPluginReceiversContext context) override {
        owner_.set_plugin_receivers(context.getParams().getAllowed());
        return kj::READY_NOW;
    }

    // P25 trunk following.
    kj::Promise<void> setTrunkFollow(SetTrunkFollowContext context) override {
        const auto params = context.getParams();
        auto id = to_vrx_id(params.getVrx());
        if (!id) {
            return to_exception(id.error());
        }
        if (auto set = owner_.trunk_follow(*id, params.getOn(), params.getMaxFollowers()); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> trunkStatus(TrunkStatusContext context) override {
        owner_.write_trunk_status(context.getResults().initStatus());
        return kj::READY_NOW;
    }

    kj::Promise<void> setTrunkRules(SetTrunkRulesContext context) override {
        const auto in = context.getParams().getRules();
        engine::TrunkRules rules;
        for (const std::uint32_t tg : in.getAllow()) {
            rules.allow.insert(tg);
        }
        for (const std::uint32_t tg : in.getDeny()) {
            rules.deny.insert(tg);
        }
        for (const auto row : in.getPriorities()) {
            rules.priority[row.getTalkgroup()] = row.getPriority();
        }
        if (auto set = owner_.set_trunk_rules(std::move(rules)); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> transcriptionStatus(TranscriptionStatusContext context) override {
        owner_.write_transcription_status(context.getResults().initStatus());
        return kj::READY_NOW;
    }

    kj::Promise<void> setVrxTranscribe(SetVrxTranscribeContext context) override {
        auto params = context.getParams();
        auto id = to_vrx_id(params.getVrx());
        if (!id) {
            return to_exception(id.error());
        }
        TranscribeChoice choice = TranscribeChoice::Auto;
        switch (params.getChoice()) {
            case schema::TranscribeChoice::AUTO: choice = TranscribeChoice::Auto; break;
            case schema::TranscribeChoice::ON: choice = TranscribeChoice::On; break;
            case schema::TranscribeChoice::OFF: choice = TranscribeChoice::Off; break;
            default:
                return to_exception(Error{std::format(
                    "setVrxTranscribe was sent choice {}, which this engine cannot name. "
                    "auto, on and off are what it knows",
                    static_cast<unsigned>(params.getChoice()))});
        }
        if (auto set = owner_.set_vrx_transcribe(*id, choice); !set) {
            return to_exception(set.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeTranscripts(SubscribeTranscriptsContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeTranscripts needs a receiver capability, and "
                                      "this request carried a null pointer in its place"});
        }
        auto node = std::make_shared<TranscriptNode>(request.getReceiver());
        owner_.add_transcript_node(node);
        schema::TranscriptSubscription::Client handle =
            kj::heap<TranscriptSubscriptionImpl>(owner_, std::move(node));
        context.getResults().setSubscription(kj::mv(handle));
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeVrxEvents(SubscribeVrxEventsContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeVrxEvents needs a receiver capability, and "
                                      "this request carried a null pointer in its place"});
        }
        auto node = std::make_shared<VrxEventNode>(request.getReceiver(), id_);

        // The capability before the registry entry, subscribeSpectrum's
        // order: a throw on the way to the client cannot leave a node that
        // nothing ends. The replay starts going out inside add, ahead of this
        // answer, which is why the client installs its callbacks first.
        schema::VrxEventSubscription::Client handle =
            kj::heap<VrxEventSubscriptionImpl>(owner_, node);
        owner_.add_vrx_event_node(node);
        context.getResults().setSubscription(kj::mv(handle));
        return kj::READY_NOW;
    }

    kj::Promise<void> vocoderPlugins(VocoderPluginsContext context) override {
        write_vocoder_plugins(context.getResults().initPlugins(), owner_.vocoders());
        return kj::READY_NOW;
    }

    kj::Promise<void> signalDecoders(SignalDecodersContext context) override {
        write_signal_decoder_plugins(context.getResults().initPlugins(), owner_.signal_set());
        return kj::READY_NOW;
    }

    kj::Promise<void> setSignalDecoder(SetSignalDecoderContext context) override {
        auto params = context.getParams();
        auto id = to_vrx_id(params.getVrx());
        if (!id) {
            return to_exception(id.error());
        }
        const std::string plugin =
            params.hasPlugin() ? std::string(params.getPlugin().cStr()) : std::string();
        auto status = owner_.set_signal_decoder(*id, params.getOn(), plugin);
        if (!status) {
            return to_exception(status.error());
        }
        write_signal_decoder_status(context.getResults().initStatus(), *status);
        return kj::READY_NOW;
    }

    kj::Promise<void> selectSignalProgram(SelectSignalProgramContext context) override {
        auto params = context.getParams();
        auto id = to_vrx_id(params.getVrx());
        if (!id) {
            return to_exception(id.error());
        }
        if (auto chosen = owner_.select_signal_program(*id, params.getProgram()); !chosen) {
            return to_exception(chosen.error());
        }
        return kj::READY_NOW;
    }

    kj::Promise<void> signalDecoderStatus(SignalDecoderStatusContext context) override {
        auto id = to_vrx_id(context.getParams().getVrx());
        if (!id) {
            return to_exception(id.error());
        }
        auto status = owner_.signal_decoder_status(*id);
        if (!status) {
            return to_exception(status.error());
        }
        write_signal_decoder_status(context.getResults().initStatus(), *status);
        return kj::READY_NOW;
    }

    kj::Promise<void> enginePlugins(EnginePluginsContext context) override {
        const plugin::EnginePluginSet* const set = owner_.engine_plugins();
        // A bool array rather than std::vector<bool>, which has no data().
        const std::size_t count = set == nullptr ? 0 : set->modules().size();
        auto running = std::make_unique<bool[]>(count);
        for (std::size_t i = 0; i < count; ++i) {
            running[i] = owner_.plugin_running(i);
        }
        write_engine_plugins(context.getResults().initPlugins(), set,
                             std::span<const bool>(running.get(), count));
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeDecoded(SubscribeDecodedContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeDecoded needs a receiver capability, and this "
                                      "request carried a null pointer in its place"});
        }

        auto id = to_vrx_id(request.getVrx());
        if (!id) {
            return to_exception(id.error());
        }

        // The engine's own words for a receiver that is not there, before the
        // decoder name is looked at: "no receiver 9" is the true answer
        // whatever was asked of it.
        auto status = owner_.engine().vrx_status(*id);
        if (!status) {
            return to_exception(status.error());
        }

        const capnp::Text::Reader asked_text = request.getDecoder();
        const std::string_view asked(asked_text.begin(), asked_text.size());
        auto resolved_spec = resolve_decoder(owner_.engine(), *id, *status, asked);
        if (!resolved_spec) {
            return to_exception(resolved_spec.error());
        }
        const DecoderSpec* const spec = *resolved_spec;

        auto node = std::make_shared<DecodedNode>(request.getReceiver(), *id, spec->name);

        // The sink goes on before the capability exists, so a refusal comes
        // back as a sentence rather than as a subscription that never
        // delivers.
        if (auto added = owner_.add_decoded(node, *status, *spec); !added) {
            return to_exception(added.error());
        }

        schema::DecodedSubscription::Client handle =
            kj::heap<DecodedSubscriptionImpl>(owner_, std::move(node));
        auto results = context.getResults();
        results.setSubscription(kj::mv(handle));
        // Copied into a std::string for its terminator: capnp::Text::Reader
        // over a pointer and a length asserts a NUL at the end, which a
        // string_view does not promise. end_audio_for_vrx's note has the
        // same trap in kj::StringPtr.
        const std::string resolved(spec->name);
        results.setDecoderResolved(resolved.c_str());
        return kj::READY_NOW;
    }

    kj::Promise<void> subscribeWidebandDecoded(SubscribeWidebandDecodedContext context) override {
        auto request = context.getParams();
        if (!request.hasReceiver()) {
            return to_exception(Error{"subscribeWidebandDecoded needs a receiver capability, and "
                                      "this request carried a null pointer in its place"});
        }
        const capnp::Text::Reader asked_text = request.getDecoder();
        const std::string_view asked(asked_text.begin(), asked_text.size());
        const DecoderSpec* spec = find_decoder(asked);
        if (spec == nullptr) {
            return to_exception(Error{std::format(
                "there is no decoder called \"{}\"; this engine has {}", asked,
                decoder_names())});
        }
        if (spec->wideband_rate == 0) {
            return to_exception(Error{std::format(
                "the {} decoder reads a receiver, not the source's own stream; add a receiver "
                "on the signal and attach it with subscribeDecoded",
                spec->name)});
        }

        const engine::VrxId route = owner_.next_wideband_route();
        auto node = std::make_shared<DecodedNode>(request.getReceiver(), route, spec->name);
        auto rate = owner_.add_wideband_decoded(node, *spec, request.getOffsetHz());
        if (!rate) {
            return to_exception(rate.error());
        }

        schema::DecodedSubscription::Client handle =
            kj::heap<DecodedSubscriptionImpl>(owner_, std::move(node));
        auto results = context.getResults();
        results.setSubscription(kj::mv(handle));
        results.setRateGranted(static_cast<std::uint64_t>(*rate));
        results.setTap(route.value);
        return kj::READY_NOW;
    }

private:
    ServerImpl& owner_;

    // This login's number, which is what VrxStatus::creatorSession names. Not
    // a capability and not a secret: a session proves itself by being held,
    // and the number only lets two receivers' creators be compared.
    const std::uint64_t id_;
    const bool observe_;
};

// The bootstrap capability, and the only thing an unauthenticated connection
// holds.
//
// ONE PER CONNECTION, carrying that connection's number for the lease. It
// holds a reference, 32 bytes and the number, all set on the loop thread, so
// login needs no lock and adds no thread. Until 2026-11-03 one was shared by
// every connection through TwoPartyServer::listen; see the note at the end of
// this block.
//
// LOGIN MINTS A FRESH SESSION PER CALL
//
// A SessionImpl holds a reference to the server and its own login number, so a
// second one costs nothing and two of them cannot disagree about the radio.
// That is what makes a second login on one connection an ordinary success
// rather than a case to defend against: the caller has already proved it holds
// the token, and a second capability grants it nothing it did not have. The
// Session's lifetime becomes the client's, and any still alive at shutdown die
// with the TwoPartyServer local, on this thread, exactly as the single
// bootstrap Session used to.
//
// From 2026-09-22 to 2026-11-03 the two sessions differed in what they
// owned: each took the receivers IT created with it when it ended. That rule
// is gone with the lease; ServerImpl::end_session has what replaced it.
//
// ONE SHARED BOOTSTRAP NO LONGER, since 2026-11-03. The lease has to know a
// connection from its neighbour, so ServerImpl::accept_loop gives each
// connection its own TwoPartyServer and an Authenticator carrying that
// connection's number.
//
// WHAT THIS PARAGRAPH USED TO SAY: "SessionImpl's only member is ServerImpl&".
// It gained the login number with the receiver lifetime rule, and a reader who
// took the old sentence as licence to mint sessions freely inside the server
// would now be minting owners.
class AuthenticatorImpl final : public schema::Authenticator::Server {
public:
    AuthenticatorImpl(ServerImpl& owner, Token token, std::uint64_t connection)
        : owner_(owner), token_(token), connection_(connection) {}

    kj::Promise<void> login(LoginContext context) override {
        const capnp::Data::Reader offered = context.getParams().getToken();
        const std::span<const std::uint8_t> bytes(
            static_cast<const std::uint8_t*>(offered.begin()), offered.size());

        if (!tokens_equal(bytes, std::span<const std::uint8_t>(token_))) {
            // The rejection says nothing about the token, and not because the
            // length is a secret: it is in the schema, in docs/rpc.md and in
            // the size of the file. There is simply nothing else true to say,
            // and "too short" would invite a caller to treat the length as
            // the thing to get right.
            return to_exception(Error{
                "login was refused: that is not this engine's token. The engine keeps it in "
                "the file it named at startup; pass those bytes, or --token-file, to the "
                "client"});
        }

        // The token first, so a caller without it learns nothing about who
        // holds the engine.
        const auto request = context.getParams();
        LeaseMode mode = LeaseMode::Claim;
        switch (request.getMode()) {
            case schema::LoginMode::CLAIM: mode = LeaseMode::Claim; break;
            case schema::LoginMode::TAKE_OVER: mode = LeaseMode::TakeOver; break;
            case schema::LoginMode::OBSERVE: mode = LeaseMode::Observe; break;
            default:
                return to_exception(Error{"login was refused: the mode is one this engine does "
                                          "not know"});
        }
        std::string holder = request.hasHolder() ? std::string(request.getHolder().cStr()) : "";
        if (holder.empty()) {
            holder = "unknown client";
        }

        auto session = kj::heap<SessionImpl>(owner_, mode == LeaseMode::Observe);
        if (mode != LeaseMode::Observe) {
            // A refused session is dropped here, and its destructor finds it
            // in no lease, so the refusal leaves nothing behind.
            if (auto joined = owner_.join_lease(session->id(), connection_, std::move(holder), mode);
                !joined) {
                return to_exception(joined.error());
            }
        }
        context.getResults().setSession(kj::mv(session));
        return kj::READY_NOW;
    }

private:
    ServerImpl& owner_;
    Token token_;
    std::uint64_t connection_;
};

// Every live connection, by the number its Authenticator carries. The accept
// loop replaces TwoPartyServer::listen, whose single shared bootstrap could
// not tell one connection from another, and a lease has to: a takeover
// closes the evicted holder's connections. Each entry is a TwoPartyServer of
// its own serving that one stream, and erasing it closes the connection and
// releases everything the far end held, as a disconnect does.
struct ServerImpl::Connections {
    struct One {
        kj::Own<kj::AsyncIoStream> stream;
        kj::Own<capnp::TwoPartyServer> rpc;
        kj::Promise<void> watch = nullptr;
    };
    std::map<std::uint64_t, One> live;
    std::uint64_t next = 1;
};

Status ServerImpl::start(const ServerOptions& options) {
    vocoders_ = options.vocoders;
    signal_set_ = options.signal_decoders;

    if (const auto root = engine_.capture_root(); root.has_value()) {
        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(*root, ec);
        const std::u8string text = (ec ? *root : absolute).lexically_normal().generic_u8string();
        capture_root_.assign(text.begin(), text.end());
        while (capture_root_.size() > 1 && capture_root_.back() == '/') {
            capture_root_.pop_back();
        }
    }

    // A retune a replay follows happens on the engine's delivery thread and
    // waits in take_followed_retunes for the pump. Rung here so it is drained
    // when it happens, not when the next frame or chunk happens to arrive.
    engine_.set_retune_sink([this] { wake_loop(); });

    // Speech to text, when the host gave a way to prepare a recogniser. Made
    // here and not on first use so the status call can answer about it from
    // the start; nothing is downloaded or loaded until the switch goes on.
    if (options.transcribe_prepare) {
        transcribe::TranscriberOptions topts;
        topts.model_name = options.transcribe_model_name;
        auto made = transcribe::Transcriber::create(
            std::move(topts), options.transcribe_prepare,
            [this](transcribe::Transcript transcript) { on_transcript(std::move(transcript)); });
        if (!made) {
            return std::unexpected(with_context(made.error(), "the speech-to-text transcriber"));
        }
        transcriber_ = std::move(*made);
        if (options.transcribe_on_start) {
            transcription_on_ = true;
            transcriber_->set_enabled(true);
        }
    }

    // Before the loop, so nothing the loop does can find a route with no lane
    // to post to.
    if (auto lanes = start_lanes(options); !lanes) {
        return lanes;
    }

    // Before the loop too. A plugin may issue commands from create, which
    // wait in plugin_commands_ for the loop's first pump.
    start_plugins(options);

    auto ready = ready_.get_future();
    try {
        loop_ = std::thread([this, options] { serve(options); });
    } catch (const std::exception& error) {
        return fail(std::format("the RPC server could not start its event loop thread: {}",
                                error.what()));
    }

    // The header requires port() to be valid the moment create() returns, so
    // the caller waits here for the bind rather than for the first connection.
    auto result = ready.get();
    if (!result) {
        loop_.join();
    }
    return result;
}

void ServerImpl::announce(Status status) {
    if (announced_) {
        return;
    }
    announced_ = true;
    ready_.set_value(std::move(status));
}

void ServerImpl::serve(ServerOptions options) {
    describe_this_thread(L"revenant rpc loop", ThreadClass::Display);
    try {
        // Declared first so it is destroyed last. Everything below holds
        // promises or capabilities belonging to this loop, and kj aborts the
        // process if a cross-thread promise is still waiting when its event
        // loop goes, so the ordering here is not style.
        auto io = kj::setupAsyncIo();

        // Not kj's own parseAddress and listen(), which set SO_REUSEADDR and
        // on Windows let a second server bind this port beside the first.
        // core/rpc/listen.h has the measurement.
        auto exclusive =
            listen_exclusive(*io.lowLevelProvider, options.bind_address, options.port);
        if (!exclusive) {
            announce(std::unexpected(with_context(exclusive.error(), "the RPC server")));
            return;
        }
        auto listener = kj::mv(*exclusive);

        // Ephemeral when ServerOptions::port was zero, which is what the test
        // suite needs and why this is read back rather than echoed.
        port_.store(static_cast<std::uint16_t>(listener->getPort()),
                    std::memory_order_release);

        // Kept for the life of the Server, not merely of this loop. A
        // cross-thread promise holds a bare reference to the executor of the
        // thread that created it, and the sink thread can be inside a fulfil
        // while this thread is on its way out.
        executor_ = kj::getCurrentThreadExecutor().addRef();

        auto shutdown = kj::newPromiseAndCrossThreadFulfiller<void>();
        shutdown_ = kj::mv(shutdown.fulfiller);

        // The bootstrap is an Authenticator, not a Session. Server::create
        // has already refused a token that is not exactly kTokenBytes, so
        // this copy cannot be short, and it is a copy because `options` is a
        // by-value parameter whose lifetime ends with this function while the
        // capability's does not.
        Token token{};
        std::copy_n(options.token.begin(), kTokenBytes, token.begin());
        Connections connections;
        connections_ = &connections;
        timer_ = &io.provider->getTimer();

        // After the RPC system so that outstanding sends are cancelled before
        // the system they were issued through is torn down.
        kj::TaskSet sends(*this);
        sends_ = &sends;

        try {
            auto serving = accept_loop(*listener, token)
                               .exclusiveJoin(pump())
                               .exclusiveJoin(kj::mv(shutdown.promise));

            // Nothing between here and the wait may throw, or the caller is
            // told the server started and then it does not.
            announce(Status{});
            serving.wait(io.waitScope);
        } catch (const kj::Exception&) {
            // create() has already returned, so there is nobody to tell. A
            // client sees the connection close, which is what it sees for any
            // other end of this server.
        }

        // These capabilities were made on this thread and have to die on it,
        // ahead of the RPC system and the loop. Leaving them to ~ServerImpl
        // would destroy them on the caller's thread.
        sends.clear();
        sends_ = nullptr;
        connections_ = nullptr;
        timer_ = nullptr;
        subscriptions_.clear();
        vrx_event_nodes_.clear();

        // Audio subscriptions hold a capability made on this thread, so they
        // are dropped here rather than left to stop(), which runs on the
        // caller's. The routes themselves stay: stop() detaches their engine
        // sinks and closes them once this thread has been joined.
        for (const auto& entry : audio_routes_) {
            const std::scoped_lock owned(entry.second->lock);
            entry.second->nodes.clear();
        }

        // Decoded-message subscribers hold one too, on the same terms.
        for (const auto& entry : decode_routes_) {
            const std::scoped_lock owned(entry.second->lock);
            entry.second->nodes.clear();
        }

        refresh_subscriber_summary();
    } catch (const kj::Exception& error) {
        announce(fail(std::format("the RPC server could not bind {}:{}: {}",
                                  options.bind_address, options.port, describe(error))));
    } catch (const std::exception& error) {
        announce(fail(std::format("the RPC server could not bind {}:{}: {}",
                                  options.bind_address, options.port, error.what())));
    } catch (...) {
        announce(fail(std::format("the RPC server could not bind {}:{}", options.bind_address,
                                  options.port)));
    }

    // A no-op on every path that got as far as announcing. It is here for the
    // ones that did not, such as a throw while the joined promise was being
    // assembled: start() waiting forever for a future nobody sets is worse
    // than any message this can produce.
    announce(fail("the RPC server's event loop ended before it reported a port"));
}

Status ServerImpl::ensure_sink() {
    std::scoped_lock held(sink_lock_);

    // Checked under the same lock stop() sets it under. A subscribeSpectrum
    // that was waiting here while stop() removed the sink would otherwise put
    // a fresh one back on the engine with nothing left to take it off, and
    // server.h promises the server removes its sink on destruction.
    if (sink_closed_) {
        return fail("this RPC server is stopping, so it will not install a spectrum sink: "
                    "nothing would remove it from the engine afterwards");
    }
    if (sink_installed_) {
        return {};
    }

    auto installed = engine_.set_spectrum_sink(
        [gate = gate_](const engine::SpectrumFrame& frame) -> Status {
            std::scoped_lock owned(gate->lock);
            return gate->owner == nullptr ? Status{} : gate->owner->on_frame(frame);
        });
    if (!installed) {
        return installed;
    }

    sink_installed_ = true;
    return {};
}

Status ServerImpl::ensure_detector() {
    // The sink first, and its error rather than the detector's. An engine
    // built with no spectrum stage refuses here in its own words, which names
    // the config field that has to change; a detector built against an empty
    // geometry would refuse in terms of bin counts instead.
    if (auto ready = ensure_sink(); !ready) {
        return ready;
    }

    // Without the lock when there is a running detector, which is every poll
    // but the first. detect_lock_ is the sigid lane's for the length of a
    // consume, and the loop thread is not to wait on it: see Published.
    if (detecting_.load(std::memory_order_acquire)) {
        return {};
    }

    std::scoped_lock held(detect_lock_);
    if (!detector_fault_.empty()) {
        return fail(detector_fault_);
    }
    if (detector_.has_value()) {
        return {};
    }

    const engine::EngineInfo& info = engine_.info();

    detect::DetectorConfig config;
    config.source_rate = info.source_rate;
    config.source_center = info.source_center;
    config.grid_channels = info.grid.channels;

    // Left at its default, and inert. Nothing inside the detector drops a
    // track for failing it, and every caller of Session::detections passes
    // its own bar, which is what docs/detection.md means by the confidence
    // threshold belonging to the display. Setting it from the first caller
    // would make one client's preference the server's.
    config.confidence_threshold = detect::DetectorConfig{}.confidence_threshold;

    // The detection threshold is different: it is engine-wide by design, and
    // one a client set before this detector existed still stands. See
    // detection_threshold_db_.
    if (detection_threshold_db_.has_value()) {
        config.detection_threshold_db = *detection_threshold_db_;
    }

    auto made = detect::Detector::create(config, info.spectrum);
    if (!made) {
        return std::unexpected(with_context(made.error(), "building the wideband detector"));
    }
    detector_ = std::move(*made);
    detector_->adopt_spur_book(spur_book_);
    annotator_.emplace([this](dsp::SampleIndex start, const capture::Annotation& annotation,
                              std::uint64_t track_id) {
        engine_.add_capture_annotation(start, annotation, track_id);
    });

    // Only on an engine with probe receivers: TierTwo::step asks the pool its
    // size and would submit nothing to an engine without one, but building it
    // there would read as labelling being on.
    if (engine_.probe_stats().size > 0) {
        auto tier_two = detect::TierTwo::create(
            detect::TierTwoConfig{.source_rate = info.source_rate});
        if (!tier_two) {
            detector_.reset();
            annotator_.reset();
            return std::unexpected(with_context(tier_two.error(), "building tier two"));
        }
        tier_two_ = std::move(*tier_two);
        tier_two_decision_ = 0;
    }

    // An empty answer for a poll that arrives before the first decision,
    // carrying the threshold and the hold, which a client needs from the
    // start.
    published_decision_ = 0;
    publish_detections_locked();

    // Published last, so the completion thread cannot find a detector that is
    // still being constructed. Release, for ensure_detector's own lock-free
    // test above.
    detecting_.store(true, std::memory_order_release);
    return {};
}

void ServerImpl::observe_front_end() {
    // detect_lock_ is held by the caller and detector_ has a value.
    const dsp::SampleIndex decided = detector_->last_decision();
    if (have_front_end_decision_ && decided == last_front_end_decision_) {
        return;
    }

    const dsp::SampleRate rate = detector_->config().source_rate;
    if (!have_front_end_decision_ || rate == 0 || decided <= last_front_end_decision_) {
        // The first decision has no interval behind it, and an index that
        // did not advance is the detector before it has decided at all.
        // Recording the position without observing is what makes the next
        // decision's interval the real one rather than a span reaching back
        // to sample zero.
        last_front_end_decision_ = decided;
        have_front_end_decision_ = true;
        return;
    }

    const double elapsed = static_cast<double>(decided - last_front_end_decision_) /
                           static_cast<double>(rate);
    last_front_end_decision_ = decided;

    // Source seconds and not wall seconds, so a capture replayed at forty
    // times realtime produces the slope it did live. Same rule detector.h
    // states for every interval on this path.
    //
    // A refusal is dropped rather than recorded. The monitor rejects a
    // geometry the detector cannot produce, so there is no reachable fault
    // here that is not already a detector fault, and this must not be the
    // thing that switches detection off.
    (void)front_end_.observe(detector_->averaged_power(), detector_->noise_floor(), elapsed);
}

detect::FrontEndObservation ServerImpl::front_end() {
    // The published one, for the reason detections() reads the published
    // tracks: the monitor is the sigid lane's, and this is the loop thread.
    // It is taken at every decision, which is the only time it moves.
    std::shared_ptr<const Published> seen;
    {
        const std::scoped_lock held(published_lock_);
        seen = published_;
    }

    // An Unmeasured reading and not the last one the monitor took, because
    // without a detector there is nothing feeding it and a stale verdict
    // would keep answering for a band nobody is watching any more. The
    // detector going withdraws the published answer, which is this.
    if (seen == nullptr) {
        return {};
    }
    return seen->front_end;
}

Expected<DetectionSnapshot> ServerImpl::detections(double min_confidence, double min_margin) {
    // From before ensure_detector, which takes detect_lock_ only on the first
    // poll, to build the detector.
    const std::uint64_t asked = engine::load_clock_ns();
    if (auto ready = ensure_detector(); !ready) {
        return std::unexpected(ready.error());
    }

    // THE PUBLISHED ANSWER AND NOT THE DETECTOR, which the sigid lane may be
    // inside. It is the lane's last decision, copied whole, so nothing here
    // can see a track list half way through a consume. WHAT THIS USED TO DO:
    // take detect_lock_ and copy detector_->tracks() under it, which made
    // the loop thread wait behind whatever frame the detector was on.
    std::shared_ptr<const Published> seen;
    {
        const std::scoped_lock held(published_lock_);
        seen = published_;
    }
    load_->detect_poll_wait_ns.fetch_add(engine::load_clock_ns() - asked,
                                        std::memory_order_relaxed);
    load_->detect_polls.fetch_add(1, std::memory_order_relaxed);
    if (seen == nullptr) {
        return fail("the wideband detector is not running");
    }
    if (!seen->fault.empty()) {
        return fail(seen->fault);
    }

    // Read off the live config beside the threshold rather than off
    // DetectorConfig{}, so a detector built with a hold other than the
    // default reports the one it is running. publish_detections_locked reads
    // both off the detector.
    DetectionSnapshot out;
    out.decisions = seen->all.decisions;
    out.last_decision = seen->all.last_decision;
    out.total = seen->all.total;
    out.threshold_db = seen->all.threshold_db;
    out.hold_seconds = seen->all.hold_seconds;
    out.noise_floor_dbfs = seen->all.noise_floor_dbfs;

    // Filtered here rather than on the client so that a busy band does not
    // put five hundred rows on the wire for a display that asked for the
    // handful above its bar. tracks() is already ascending in frequency and a
    // filter preserves that.
    //
    // BOTH BARS, AND A TRACK HAS TO CLEAR BOTH. They ask independent questions
    // and a caller wanting one passes zero for the other, so anding them is
    // what makes "persistent AND strong" expressible without a third call.
    out.tracks.reserve(seen->all.tracks.size());
    for (const detect::Track& track : seen->all.tracks) {
        if (track.confidence >= min_confidence && track.margin_confidence >= min_margin) {
            out.tracks.push_back(track);
        }
    }
    return out;
}

Status ServerImpl::set_detection_threshold(double threshold_db) {
    if (!std::isfinite(threshold_db) || threshold_db < kMinDetectionThresholdDb ||
        threshold_db > kMaxDetectionThresholdDb) {
        return fail(std::format(
            "the detection threshold was {} and it has to be between {} and {} dB of SNR in "
            "the 2500 Hz reference bandwidth",
            threshold_db, kMinDetectionThresholdDb, kMaxDetectionThresholdDb));
    }

    if (auto ready = ensure_detector(); !ready) {
        return ready;
    }

    std::scoped_lock held(detect_lock_);
    if (!detector_fault_.empty()) {
        return fail(detector_fault_);
    }
    if (!detector_.has_value()) {
        return fail("the wideband detector is not running");
    }

    // The confidence threshold is passed back unchanged. set_thresholds takes
    // both because the detector validates them as a pair, and this call is
    // about the other one.
    auto applied =
        detector_->set_thresholds(threshold_db, detector_->config().confidence_threshold);

    // Republished at once rather than at the next decision, so a poll that
    // follows this call reports the threshold it set. Kept only once the
    // detector has taken it, so a value it refused is never handed to the
    // next one.
    if (applied) {
        detection_threshold_db_ = threshold_db;
        publish_detections_locked();
    }
    return applied;
}

// ---------------------------------------------------------------------------
// RDS
// ---------------------------------------------------------------------------

namespace {

// The four conditions core/rpc/revenant.capnp states, asked in order and
// answered one at a time.
//
// THE NATURAL BAR IS THE RATE ALONE AND THE RATE ALONE CERTIFIES ONE SHAPE
// OUT OF FOUR. A receiver on the right rate with an AM detector in front of
// it produces audio with no subcarrier anywhere; a WFM receiver at 171000
// whose passband was clamped to a channel too narrow to hold 59375 Hz
// produces a composite with the data band cut off. Neither decodes, neither
// faults, and both look exactly like a station that has no RDS.
[[nodiscard]] Status rds_receiver_is_suitable(const engine::VrxStatus& status) {
    const std::uint32_t id = status.id.value;
    const engine::Demod mode = status.params.demod;

    // 1. Only a discriminator produces a composite. NFM is admitted beside
    //    WFM: core/shaders/vrx_demod.comp reaches the same atan2 branch for
    //    both, only the gain differs, and the decoder is scale invariant.
    if (mode != engine::Demod::Nfm && mode != engine::Demod::Wfm) {
        return fail(std::format(
            "receiver {} is {} and RDS is decoded from an FM composite, which only a "
            "discriminator produces. An envelope detector and the four product detectors "
            "give audio with no 57 kHz subcarrier in it at any rate. Point a receiver with "
            "demod wfm at the station",
            id, engine::demod_name(mode)));
    }

    // 2. Real and mono. Today this is exactly what condition 1 already
    //    excluded, because the raw tap is the only thing in the tree that
    //    writes an interleaved complex pair and it is not a discriminator.
    //    There is nothing left to ask here, so nothing is asked; the guard
    //    that survives is in on_rds_chunk, which refuses a chunk whose
    //    channel count is not one rather than reading I and Q as
    //    consecutive samples of a signal that does not exist. Stated so
    //    that a reader counting four conditions against three checks knows
    //    which one moved and where it went.

    // 3. The audio rate, against the RECEIVER's bound rather than the
    //    decoder's.
    // EFFECTIVE AND NOT THE ECHO. VrxStatus::resolved_audio_rate is the rate
    // the receiver actually runs at, and vrx.h says of it in as many words:
    // "Everything below that asks a question OF the audio rate asks it here."
    // This guard asked the echo, which is zero whenever the request named no
    // rate, so it refused every receiver created the ordinary way.
    //
    // WHAT THIS REFUSAL USED TO SAY, and its premise was false. It read
    // "receiver {} took the engine's default audio rate, which is not a number
    // this server can read: VrxParams::audioRate comes back as the verbatim
    // zero that was sent and EngineInfo does not carry the default." The
    // server can read it. It is on the status this function already holds, put
    // there for exactly this reason after applied_deemphasis and
    // decoding_stereo were caught answering against the echo. Only this guard
    // was left asking the wrong field.
    //
    // The answer usually still refuses, because the default resolves to 48000
    // and 48000 cannot carry a 57 kHz subcarrier. What changes is that the
    // refusal below now names the rate and the bound, which is something an
    // operator can act on, rather than reporting that the number is unknowable.
    const dsp::SampleRate audio_rate = status.effective_audio_rate();
    if (audio_rate <= 0) {
        // A default-constructed status and not a receiver: resolved_audio_rate
        // is zero when nobody filled it in, and the echo is zero when the
        // request named no rate, so both being zero means there is nothing
        // here to ask about.
        return fail(std::format(
            "receiver {} reports no audio rate at all, neither the rate it was asked for nor "
            "the rate it resolved to. That is a status nothing filled in rather than a "
            "receiver running at an unusable rate, so the receiver is the thing to check",
            id));
    }

    const dsp::SampleRate demod_rate = status.demod_rate;
    const bool decimated = demod_rate > audio_rate;
    const dsp::SampleRate bound =
        decimated ? kFilteredCompositeRateHz : decode::kMinimumRateHz;
    if (audio_rate < bound) {
        if (decimated) {
            return fail(std::format(
                "receiver {} runs at {} S/s of audio and a composite from a receiver needs "
                "at least {}. It demodulates at {} and decimates by {}, so it has an audio "
                "filter whose passband edge is 0.4 of the audio rate, which is {} Hz: the "
                "composite reaches {} Hz and the top of the data band is already in the "
                "stopband. The decoder's own bound is {}, and it is lower because a "
                "composite from a file or a modulator went through no such filter. State "
                "171000 on the receiver: it is three times the 57 kHz subcarrier and 144 "
                "times the 1187.5 bit/s bit rate, both exact",
                id, audio_rate, kFilteredCompositeRateHz, demod_rate,
                demod_rate / std::max<dsp::SampleRate>(audio_rate, 1),
                (audio_rate * 2) / 5, kCompositeTopHz, decode::kMinimumRateHz));
        }
        return fail(std::format(
            "receiver {} runs at {} S/s of audio and the composite reaches {} Hz, so the "
            "decoder needs at least {}. Its decimation resolved to one, so the planner "
            "designed no audio filter and this is the decoder's own bound rather than the "
            "receiver's higher one. State 171000 on the receiver: it is three times the "
            "57 kHz subcarrier and 144 times the 1187.5 bit/s bit rate, both exact",
            id, audio_rate, kCompositeTopHz, decode::kMinimumRateHz));
    }

    // 4. The granted passband, read off the placement rather than the
    //    request, because each edge is fitted on its own and a request too
    //    wide on one side keeps the other edge where it was.
    //
    //    NECESSARY AND NOT SUFFICIENT, which is why this is a bar and not a
    //    prediction. Carson for a multiplex deviating 75 kHz and reaching
    //    59375 Hz is about 268750 Hz, so the ordinary 200 kHz broadcast
    //    passband already truncates the sidebands and a receiver at the
    //    bare minimum here will decode worse than one at 200000. The health
    //    counters are how a client finds that out.
    const engine::VrxPlacement& placement = status.placement;
    if (placement.granted_low > -kCompositeTopHz ||
        placement.granted_high < kCompositeTopHz) {
        return fail(std::format(
            "receiver {} was granted the passband {} to {} Hz about its centre and the FM "
            "composite reaches {} Hz either side, so the data band is outside the filter. "
            "{}Widen the receiver, or place it on a grid with wider channels: one channel is "
            "{} S/s here and a receiver cannot be given more than half of that either side "
            "of where it sits",
            id, placement.granted_low, placement.granted_high, kCompositeTopHz,
            placement.bandwidth_clamped
                ? "The request was clamped to what one grid channel can carry. "
                : "",
            placement.channel_rate));
    }

    return {};
}

// A decode lane, with route.lock held by the lane's work that got here.
//
// A free function and not a ServerImpl member, which is the whole of the
// difference from on_audio_chunk and is worth the line it costs to say: it
// reaches nothing but the route it is handed, so there is no owner pointer
// to check and no gate to close. A sink call still running when the Server
// is destroyed writes into a route the callable itself keeps alive.
//
// Returns void because there is nothing it could usefully refuse. The
// decoder has no error channel of its own, and the graph turns a refusing
// sink into a failing dispatch, so the two things that can go wrong are
// recorded in the route and reported to the next poll instead.
void decode_rds_chunk(RdsRoute& route, const engine::AudioChunk& chunk) {
    if (!route.fault.empty()) {
        return;
    }

    // THE RETUNE FENCE, and it is asked BEFORE the two shape checks below.
    // A chunk recorded at the old tuning is still a chunk this receiver
    // produced at this receiver's shape, so faulting on it says nothing the
    // next chunk will not say; discarding it first keeps the fence one rule
    // rather than a rule with an exception in front of it.
    //
    // The epoch is recorded whether the chunk is decoded or discarded,
    // because it is what says the fence has been crossed. See
    // RdsRoute::epoch_target for the whole of the arrangement.
    //
    // A MAXIMUM AND NOT AN ASSIGNMENT. The graph delivers chunks in
    // submission order on one completion thread, so this is nondecreasing
    // already and the max costs a comparison; what it buys is that the
    // fence cannot be reopened by a chunk arriving out of order, which is
    // the failure that would be silent if the ordering guarantee ever
    // changed.
    route.epoch_reached = std::max(route.epoch_reached, chunk.tuning_epoch);
    if (route.discarding()) {
        // Recorded before the retune landed. Discarding it is the point:
        // the decoder was cleared for the new tuning the moment the client
        // asked, and these samples are the transmitter it left.
        ++route.chunks_discarded;
        return;
    }

    // The two things a chunk can be that the decoder was not built for. Both
    // are recorded rather than returned: a sink that refuses fails the
    // dispatch and ends the run, and losing the radio over a decoder is the
    // wrong trade for the same reason it is wrong for the detector.
    if (chunk.channels != 1) {
        route.fault = std::format(
            "receiver {} delivered {} interleaved channels and the decoder was built for a "
            "real mono composite. Reading an interleaved pair as consecutive samples "
            "decodes a signal that does not exist, so this decoder stopped",
            route.vrx.value, chunk.channels);
        return;
    }
    if (chunk.rate != route.composite_rate) {
        route.fault = std::format(
            "receiver {} delivered audio at {} S/s and the decoder was built for {}. Its "
            "loops are sized by the rate, so the ones running now are for a rate the "
            "receiver is not producing, and this decoder stopped rather than reporting a "
            "subcarrier offset that is an artefact of the mismatch",
            route.vrx.value, chunk.rate, route.composite_rate);
        return;
    }

    // A muted chunk is fed like any other. core/engine/graph.cpp writes
    // zeros into the readback buffer when the gate is shut, and those zeros
    // are what the receiver produced: skipping them would take the
    // composite timeline out of step with samplesConsumed, which is the unit
    // both sample indices on the wire are stated in. A gated receiver simply
    // loses lock, which is the truth about what reached it.

    // One std::function built per chunk and not per sample. It captures one
    // pointer, which MSVC's small-object buffer holds inline, so the
    // per-chunk cost is a construction and no allocation.
    route.bits.process(chunk.samples, [&route](bool bit) {
        const std::uint64_t before = route.groups.groups_decoded();
        route.groups.feed(bit);
        if (route.groups.groups_decoded() == before) {
            return;
        }

        // Read inside the sink rather than after the chunk, so the index is
        // the sample the group's last bit came out of rather than the end of
        // whatever buffer happened to carry it. A chunk is about 12 ms of
        // composite at the block sizes this tree runs and a group is 87.6
        // ms, so chunk resolution would have been visible.
        const std::uint64_t at = route.bits.status().samples_consumed;
        route.last_group_sample = at;

        // TA can only move when a group completes, so it is asked here
        // rather than per bit.
        const decode::StationState& state = route.groups.state();
        if (!state.ta_valid) {
            return;
        }
        if (!route.ta_seen) {
            route.ta_seen = true;
            route.last_ta = state.ta;
            return;
        }
        if (state.ta != route.last_ta) {
            route.last_ta = state.ta;
            route.ta_changed_at = at;
        }
    });
}

}  // namespace

Expected<RdsSnapshot> ServerImpl::rds_station(engine::VrxId vrx) {
    // The receiver first, on every poll and not only on the first. It is one
    // map lookup in the graph and it is what makes a decoder outliving its
    // receiver impossible to read: a removal by any path, including one this
    // session never saw, is answered in the engine's own words here and the
    // decoder is dropped on the way out.
    auto status = engine_.vrx_status(vrx);
    if (!status) {
        end_rds_for_vrx(vrx);
        return std::unexpected(status.error());
    }

    std::shared_ptr<RdsRoute> route;
    if (auto found = rds_routes_.find(vrx.value); found != rds_routes_.end()) {
        route = found->second;
    } else {
        // THE DEFAULT REGION IS STATED HERE AND NOWHERE ELSE, and it is RDS.
        // A client that has not called setRdsRegion gets EN 50067's reading
        // of the bitstream, reads it back off RdsStation::region, and can
        // change it. There is no inference from the tuned frequency and
        // there is deliberately none: core/decode/rds_groups.h has the
        // argument, and a server that guessed would be making a setting
        // look like a measurement.
        auto built = open_rds(*status, decode::Region::kRds);
        if (!built) {
            return std::unexpected(built.error());
        }
        route = std::move(*built);
    }

    // The station as of the last chunk the engine delivered rather than the
    // last one the lane reached. See DecodeLane::drain.
    drain_lane(route->lane);
    const std::scoped_lock held(route->lock);

    // A FAULTED DECODER ANSWERS RATHER THAN REFUSING, and it is the one
    // place this departs from the detector's precedent.
    //
    // Until 2026-09-20 this returned fail(route->fault), which put the
    // sentence on the wire as an exception. Two things were wrong with that.
    // It threw away everything the decoder had accumulated before the bad
    // chunk, which is still true about the station and is the only record of
    // it there will ever be, since the fault is terminal. And it put "this
    // decoder stopped" on the same channel as "no receiver 9 is registered",
    // so a client telling them apart had to match prose.
    //
    // The detector keeps refusing and should: its fault means consume()
    // rejected a geometry, so the track list no longer describes anything.
    // An RDS fault leaves a station struct that was true when it was last
    // written, and freezing a true thing is not the same as holding a false
    // one. RdsStation::fault on the wire is what says which it is.
    RdsSnapshot out;
    out.fault = route->fault;
    out.state = route->groups.state();
    out.bits = route->bits.status();
    out.region = route->region;
    out.sync = route->groups.sync_state();
    out.bits_fed = route->groups.bits_fed();
    out.groups_decoded = route->groups.groups_decoded();
    out.blocks_good = route->groups.blocks_good();
    out.blocks_corrected = route->groups.blocks_corrected();
    out.blocks_dropped = route->groups.blocks_dropped();
    out.sync_acquisitions = route->groups.sync_acquisitions();
    out.sync_losses = route->groups.sync_losses();
    out.composite_rate = route->composite_rate;
    out.last_group_sample = route->last_group_sample;
    out.ta_changed_at = route->ta_changed_at;
    out.discarding = route->discarding();
    out.chunks_discarded = route->chunks_discarded;
    return out;
}

// ENGINE-WIDE THROUGH THE RECEIVER, which is a decision and not an oversight.
//
// rds_routes_ is keyed by receiver and not by session, so two clients polling
// one receiver share one decoder and this call from either clears what the
// other accumulated. set_detection_threshold is engine-wide and says so; this
// is the same choice made at the width of the thing it configures. There is
// one detector, so a threshold is per engine. There is one decoder per
// receiver, so a region is per receiver.
//
// The receiver is what makes that right. It is already shared state: two
// sessions on one share its centre, its filter and its squelch, and
// setVrxParams from either already clears the other's station through
// reset_rds_for_vrx. A per-session decoder would put one decode per client
// per receiver on a decode lane, which is the cost the whole
// build-on-first-ask arrangement exists to hold down, and it would let two
// clients disagree about a station that is one station. A client that wants
// its own region adds its own receiver, which it is already doing to reach a
// composite rate.
Status ServerImpl::set_rds_region(engine::VrxId vrx, decode::Region region) {
    auto status = engine_.vrx_status(vrx);
    if (!status) {
        end_rds_for_vrx(vrx);
        return std::unexpected(status.error());
    }

    auto found = rds_routes_.find(vrx.value);
    if (found == rds_routes_.end()) {
        // Built at the region asked for rather than built at the default and
        // then reset, so the client presetting a region pays nothing and
        // learns about an unsuitable receiver now.
        auto built = open_rds(*status, region);
        if (!built) {
            return std::unexpected(built.error());
        }
        return {};
    }

    const std::shared_ptr<RdsRoute>& route = found->second;
    const std::scoped_lock held(route->lock);

    route->region = region;

    // BOTH LAYERS, INCLUDING THE ONE THE REGION DOES NOT REACH.
    //
    // The physical layer knows nothing about regions, so resetting it costs
    // a reacquisition, about half a second, for no decoding benefit. It is
    // reset anyway because every counter in RdsHealth is documented as
    // cumulative from the moment the decoder was built, and a client
    // differences two polls to get a rate. Clearing the block layer's
    // counters and not the bit layer's would leave one struct with two
    // epochs in it, and a difference taken across the change would divide
    // one layer's delta by the other's elapsed samples.
    //
    // The same reset also puts samplesConsumed back to zero, which is the
    // unit lastGroupSample and taChangedAt are stated in, so those two go
    // with it.
    route->bits.reset();
    route->groups = decode::RdsDecoder(region);
    route->last_group_sample = 0;
    route->ta_changed_at = 0;
    route->ta_seen = false;
    route->last_ta = false;

    // AND NO FENCE, which is the one thing this does not share with
    // reset_rds_for_vrx. A region change does not move the receiver, so the
    // chunks in flight are the same transmitter this decoder was already
    // listening to and feeding them to the rebuilt decoder is right. What
    // changed is the reading of the bytes, and none of those bytes has
    // arrived yet.
    //
    // The fault is NOT cleared, on the same terms reset_rds_for_vrx states:
    // a fault here means the receiver delivered a chunk that was not what
    // the decoder was built for, the two things that can be wrong are both
    // shape, and a region is not a shape. Clearing it would let a receiver
    // that has already delivered the wrong thing look healthy for one poll.
    return {};
}

Expected<std::shared_ptr<RdsRoute>> ServerImpl::start_rds(const engine::VrxStatus& status,
                                                          decode::Region region,
                                                          std::optional<engine::VrxId> key) {
    if (auto suitable = rds_receiver_is_suitable(status); !suitable) {
        return std::unexpected(suitable.error());
    }

    decode::RdsBitsConfig config;
    config.rate = status.params.audio_rate;

    auto sync = decode::RdsBitSync::create(config);
    if (!sync) {
        return std::unexpected(with_context(
            sync.error(),
            std::format("building the RDS decoder for receiver {}", status.id.value)));
    }

    auto route = std::make_shared<RdsRoute>(
        status.id, static_cast<std::uint32_t>(status.params.audio_rate), region,
        std::move(*sync));

    // THE FENCE STARTS WHERE THE RECEIVER IS, not at zero. A decoder built
    // on a receiver that has been retuned nine times must not accept a
    // chunk stamped with an older epoch, and the attach cannot rule one out
    // on ordering alone: it is a control op like the retune, so reasoning
    // about which of the two the recording thread reaches first is exactly
    // the kind of argument that stops being true when one of them moves.
    // Reading the target off the receiver makes the question local.
    route->epoch_target = status.tuning_epoch;

    // sink_lock_ is held ACROSS the attach and not merely checked before it,
    // which is what add_audio does and for the same reason. stop() sets
    // sink_closed_ under this lock while the loop thread is still running,
    // so a check that released the lock first would leave a window in which
    // this installs a sink stop() had already decided to install no more of.
    // That window closes either way here, because stop() joins the loop
    // before it walks rds_routes_ and would find the late entry, but a
    // correctness argument that rests on the order of two unrelated
    // functions is the kind that stops being true when one of them moves.
    const std::scoped_lock held(sink_lock_);
    if (sink_closed_) {
        return fail("this server is stopping and will install no further sinks");
    }

    // attach rather than set, which is the seam core/engine/engine.h exists
    // for: a recording, a loudspeaker or an audio subscription already on
    // this receiver keeps its audio and this decoder joins beside it.
    route->lane = pick_lane();
    auto attached = engine_.attach_audio_sink(
        status.id, lane_sink(route->lane, std::make_shared<const LaneWork>(
                                              [route, load = load_](const engine::AudioChunk& chunk) {
                                                  const engine::LoadTimer timed(load->rds_ns);
                                                  const std::scoped_lock owned(route->lock);
                                                  decode_rds_chunk(*route, chunk);
                                              })));
    if (!attached) {
        return std::unexpected(attached.error());
    }
    route->sink = *attached;

    rds_routes_.emplace(key.value_or(status.id).value, route);
    return route;
}

Expected<std::shared_ptr<RdsRoute>> ServerImpl::open_rds(const engine::VrxStatus& listener,
                                                         decode::Region region) {
    // A WFM receiver below the rate a filtered composite needs is a listener
    // hearing programme audio, stereo by default. Everything else goes to
    // start_rds as it is, which refuses what cannot carry a composite in its
    // own words, as it always has.
    const bool below = listener.params.audio_rate < kFilteredCompositeRateHz;
    if (listener.params.demod != engine::Demod::Wfm || !below) {
        return start_rds(listener, region);
    }

    // THE COMPANION: the listener's tuning at the composite rate, with nothing
    // on it that is for an ear. Squelch open, because a decoder behind a gate
    // the operator set for listening would lose sync every time it closed;
    // and the noise blanker, the notches and noise reduction off, because each
    // reshapes the band the 57 kHz subcarrier is in. Stereo off, which
    // engine::resolve_stereo does at this rate anyway, said here so the
    // intent does not rest on a threshold in another file.
    engine::VrxParams params = listener.params;
    params.audio_rate = static_cast<dsp::SampleRate>(decode::RdsBitsConfig{}.rate);
    params.stereo = false;
    params.squelch_dbfs = -200.0;
    params.nb_enabled = false;
    params.notch_enabled = false;
    params.auto_notch_enabled = false;
    params.nr_enabled = false;
    params.profile_enabled = false;

    auto added = engine_.add_vrx(params);
    if (!added) {
        return std::unexpected(with_context(
            added.error(),
            std::format("opening a {} S/s companion beside receiver {} to decode its RDS "
                        "without taking its stereo",
                        params.audio_rate, listener.id.value)));
    }
    auto status = engine_.vrx_status(*added);
    if (!status) {
        static_cast<void>(engine_.remove_vrx(*added));
        return std::unexpected(status.error());
    }
    auto route = start_rds(*status, region, listener.id);
    if (!route) {
        static_cast<void>(engine_.remove_vrx(*added));
        return std::unexpected(with_context(
            route.error(),
            std::format("receiver {} is WFM at {} S/s, so its RDS is read from a companion "
                        "at {} S/s on the same tuning, and the companion was refused",
                        listener.id.value, listener.params.audio_rate, params.audio_rate)));
    }
    (*route)->companion = true;
    rds_companions_.insert(added->value);
    return route;
}

void ServerImpl::retune_rds_companion(engine::VrxId listener, const engine::VrxParams& params) {
    auto found = rds_routes_.find(listener.value);
    if (found == rds_routes_.end() || !found->second->companion) {
        return;
    }
    const engine::VrxId companion = found->second->vrx;
    auto current = engine_.vrx_status(companion);
    if (!current) {
        // Gone already; the next poll ends the route and reopens it.
        end_rds_for_vrx(listener);
        return;
    }

    // The listener's tuning and filter, the companion's own rate and the
    // switches open_rds turned off. A listener that left WFM was rebuilt under
    // a new id and is not here, so the demodulator cannot have changed.
    engine::VrxParams moved = current->params;
    moved.center = params.center;
    moved.bandwidth = params.bandwidth;
    moved.passband_low = params.passband_low;
    moved.passband_high = params.passband_high;
    if (auto applied = engine_.set_vrx_params(companion, moved); !applied) {
        // Refused where the listener was not, a passband the composite rate
        // cannot carry among them. The route ends rather than decoding the
        // old tuning; the next rdsStation poll says why in start_rds's words.
        end_rds_for_vrx(listener);
    }
}

void ServerImpl::end_rds_for_vrx(engine::VrxId vrx) {
    auto found = rds_routes_.find(vrx.value);
    if (found == rds_routes_.end()) {
        return;
    }

    auto route = found->second;
    rds_routes_.erase(found);

    // UNCONDITIONALLY, AND sink_lock_ IS NOT TAKEN FOR IT.
    //
    // This used to run under sink_lock_ and only when sink_closed_ was
    // clear, with a comment justifying the discarded return value and saying
    // nothing about the skip. There is no ordering that makes the skip safe,
    // and the one that looks like it does is the one that breaks it: stop()
    // sets sink_closed_ under sink_lock_ while the loop thread is STILL
    // RUNNING, and only walks rds_routes_ after joining it. This function is
    // loop-thread only and erases the route from that map BEFORE detaching.
    // So a removeVrx handled in the window between the flag and the join
    // erased the entry, skipped the detach, and left stop()'s walk nothing
    // to find: the engine kept the callable, the callable kept the route
    // alive through its own shared_ptr, and the decoder ran on for the life
    // of the engine, decoding a receiver nobody could reach.
    //
    // sink_closed_ answers a different question. It exists to stop a sink
    // being INSTALLED after stop() has decided which ones it will take off,
    // which is why start_rds checks it across the attach. Taking one off is
    // always allowed and always right: stop() itself detaches after setting
    // the flag.
    //
    // Discarded, though, for the reason it always was: the only failures are
    // a receiver the graph no longer knows, which is the ordinary teardown
    // order and the usual way this function is reached, and a token already
    // detached, which stop() would have done.
    static_cast<void>(engine_.detach_audio_sink(route->vrx, route->sink));

    // A companion goes with its route: nothing else holds it, and no client
    // can see it to remove it. Discarded for the detach's reason above.
    if (route->companion) {
        rds_companions_.erase(route->vrx.value);
        static_cast<void>(engine_.remove_vrx(route->vrx));
    }

    // Taken and released, which is what waits for a sink call that was
    // already inside the decoder when the detach was queued. The detach is
    // asynchronous, so a dispatch recorded before it can still arrive; the
    // route outlives this scope in the callable's own shared_ptr and its
    // decode reaches nothing but itself, so a late call is harmless once
    // this has returned.
    const std::scoped_lock owned(route->lock);
}

// ---------------------------------------------------------------------------
// Receiver lifetime
// ---------------------------------------------------------------------------

void ServerImpl::record_vrx(engine::VrxId vrx, std::uint64_t session, bool keep, bool client) {
    vrx_owners_[vrx.value] = VrxOwner{.session = session, .keep = keep, .client = client};
    emit_plugin_event(vrx_event(RV_ENGINE_EVENT_VRX_ADDED, vrx), vrx);
    announce_vrx_added(vrx);
}

VrxOwner ServerImpl::owner_of(engine::VrxId vrx) const {
    const auto found = vrx_owners_.find(vrx.value);
    return found == vrx_owners_.end() ? VrxOwner{} : found->second;
}

void ServerImpl::after_vrx_removed(engine::VrxId vrx, kj::StringPtr reason) {
    // First, while the ownership record still says whose it was.
    {
        plugin::Event event;
        event.type = RV_ENGINE_EVENT_VRX_REMOVED;
        event.vrx = vrx.value;
        event.text = std::string(reason.cStr(), reason.size());
        emit_plugin_event(event, vrx);
    }
    trunk_vrx_removed(vrx);  // P25 trunk following

    // The clients, on the same terms: the owner they are told is the record's.
    announce_vrx_removed(vrx, reason);

    end_signal_decoder(vrx);
    end_audio_for_vrx(vrx, reason);

    // And the decoder, which needs no message: rdsStation is a poll, so the
    // next one answers with the engine's own "no receiver N is registered"
    // rather than with a station that stopped moving. This is what takes the
    // sink off promptly; a removal that went through neither removeVrx nor a
    // session ending is cleaned up by that next poll instead.
    end_rds_for_vrx(vrx);

    // And every event decoder, which does need a message: a decoded-message
    // stream that simply stops is what a quiet channel looks like, for the
    // reason audio's does.
    end_decoded_for_vrx(vrx, reason);

    vrx_owners_.erase(vrx.value);
    transcribe_choices_.erase(vrx.value);
}

// ---------------------------------------------------------------------------
// The lease
// ---------------------------------------------------------------------------

namespace {

// ISO 8601 local time with its offset, to the second: 2026-11-03T14:05:09-05:00.
// The offset is there so a client in another zone, the phone among them, reads
// the same instant.
[[nodiscard]] std::string lease_time_now() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[40] = {};
    if (std::strftime(text, sizeof text, "%Y-%m-%dT%H:%M:%S%z", &local) == 0) {
        return {};
    }
    std::string out(text);
    // strftime's %z is +hhmm; the extended form the date uses wants +hh:mm.
    if (out.size() >= 5) {
        out.insert(out.size() - 2, ":");
    }
    return out;
}

}  // namespace

Status ServerImpl::join_lease(std::uint64_t session, std::uint64_t connection, std::string holder,
                              LeaseMode mode) {
    if (!lease_.has_value()) {
        lease_ = Lease{.holder = std::move(holder), .since = lease_time_now(), .sessions = {}};
        lease_->sessions[session] = connection;
        return {};
    }
    if (lease_->holder == holder) {
        lease_->sessions[session] = connection;
        return {};
    }
    if (mode == LeaseMode::Claim) {
        // Verbatim: the spec fixes this text and clients parse it.
        return fail(std::format("in use: {} since {}", lease_->holder, lease_->since));
    }

    // A takeover. The old holder's receivers stay where they are, which is
    // the point: the new holder inherits the radio as it is.
    Lease old = std::move(*lease_);
    lease_ = Lease{.holder = holder, .since = lease_time_now(), .sessions = {}};
    lease_->sessions[session] = connection;
    last_taken_by_ = holder;

    kj::Vector<kj::Promise<void>> told;
    for (const auto& node : vrx_event_nodes_) {
        if (node->cancelled || !old.sessions.contains(node->session)) {
            continue;
        }
        auto request = node->receiver.leaseLostRequest();
        request.setNewHolder(kj::StringPtr(holder.c_str()));
        told.add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
    }

    std::vector<std::uint64_t> doomed;
    for (const auto& entry : old.sessions) {
        const std::uint64_t conn = entry.second;
        if (conn != connection && std::ranges::find(doomed, conn) == doomed.end()) {
            doomed.push_back(conn);
        }
    }
    close_connections_later(std::move(doomed), kj::joinPromises(told.releaseAsArray()));
    return {};
}

bool ServerImpl::holds_lease(std::uint64_t session) const {
    return lease_.has_value() && lease_->sessions.contains(session);
}

// Closed once the leaseLost notices have gone out, or after two seconds if a
// stalled client never answers one: a holder that cannot be told must still
// lose the radio.
void ServerImpl::close_connections_later(std::vector<std::uint64_t> connections,
                                         kj::Promise<void> after) {
    if (sends_ == nullptr || timer_ == nullptr || connections.empty()) {
        return;
    }
    sends_->add(after.exclusiveJoin(timer_->afterDelay(2 * kj::SECONDS))
                    .then([this, connections = std::move(connections)]() {
                        if (connections_ == nullptr) {
                            return;
                        }
                        for (const std::uint64_t id : connections) {
                            connections_->live.erase(id);
                        }
                    }));
}

kj::Promise<void> ServerImpl::accept_loop(kj::ConnectionReceiver& listener, Token token) {
    return listener.accept().then([this, &listener, token](kj::Own<kj::AsyncIoStream>&& stream) {
        if (connections_ != nullptr) {
            const std::uint64_t id = connections_->next++;
            auto& one = connections_->live[id];
            one.stream = kj::mv(stream);
            one.rpc = kj::heap<capnp::TwoPartyServer>(
                kj::heap<AuthenticatorImpl>(*this, token, id));
            one.watch = one.rpc->accept(*one.stream)
                            .then([this, id]() { forget_connection(id); },
                                  [this, id](kj::Exception&&) { forget_connection(id); })
                            .eagerlyEvaluate(nullptr);
        }
        return accept_loop(listener, token);
    });
}

// Not erased here: this runs inside the connection's own watch promise, which
// the entry holds.
void ServerImpl::forget_connection(std::uint64_t connection) {
    if (sends_ == nullptr) {
        return;
    }
    sends_->add(kj::evalLater([this, connection]() {
        if (connections_ != nullptr) {
            connections_->live.erase(connection);
        }
    }));
}

// WHAT A SESSION ENDING TAKES WITH IT, since 2026-11-03: nothing, unless it was
// the lease holder's last claiming session. Then the lease ends without a
// takeover and the receivers clients opened go with it, kept ones excepted.
// Receivers a plugin or the trunk follower opened stay, because their opener
// is still running. A session of a lease that was taken over is in no lease
// and ends nothing; its receivers already belong to the new holder.
//
// Until 2026-11-03 a session took the receivers IT created with it, which
// made a phone's receivers vanish under the desktop and the reverse; with one
// user there is nobody for a receiver to belong to but that user.
//
// The subscriptions this session held need nothing from here. Each is a
// capability that died with the session's connection, and its own destructor
// has already ended it by the time this runs, or will.
//
// WHY A DESTRUCTOR. A connection releases every capability it exported when it
// goes, however it goes, so the Session's destructor is the one event that
// happens exactly once for every way a client can leave, a crash included.
void ServerImpl::end_session(std::uint64_t session) {
    if (!lease_.has_value() || !lease_->sessions.contains(session)) {
        return;
    }
    lease_->sessions.erase(session);
    if (!lease_->sessions.empty()) {
        return;
    }
    lease_.reset();

    std::vector<std::uint32_t> doomed;
    for (const auto& [id, owner] : vrx_owners_) {
        if (owner.client && !owner.keep) {
            doomed.push_back(id);
        }
    }

    for (const std::uint32_t id : doomed) {
        const engine::VrxId vrx{id};

        // Discarded, and the cleanup below runs either way. The engine refuses
        // only a receiver it no longer holds, which a front-end retune or a
        // closed source can have done already, and in that case the server's
        // own state is the only thing left to take down.
        static_cast<void>(engine_.remove_vrx(vrx));
        after_vrx_removed(vrx, "the lease holder's last session ended, and this receiver was "
                               "not created with keep");
    }
}

void ServerImpl::forget_across_retune() {
    forget_detector();

    // detector_fault_ is deliberately left alone. A detector that faulted
    // did so for a reason that has nothing to do with where the front end
    // is pointed, and clearing it here would rebuild the same fault on the
    // next poll while making it look like the retune had fixed something.

    for (const engine::VrxId id : engine_.vrx_ids()) {
        auto status = engine_.vrx_status(id);
        if (!status) {
            // Removed between the tune and this pass. reset_rds_for_vrx
            // would have nothing to fence against, and the next poll drops
            // the route anyway.
            continue;
        }
        reset_rds_for_vrx(id, status->tuning_epoch);
        reset_decoded_for_vrx(id, *status);
        reset_audio_for_vrx(id, status->tuning_epoch);
        follow_signal_decoder(id);
    }
}

void ServerImpl::flush_capture_annotations() {
    {
        std::scoped_lock held(detect_lock_);
        if (annotator_.has_value()) {
            annotator_->finish();
        }
    }
    finish_decoded_annotations();
}

void ServerImpl::forget_detector() {
    {
        std::scoped_lock held(detect_lock_);

        // The completion thread checks this before it offers a frame, so
        // clearing it first stops frames from the new centre being copied
        // for a detector that is going; the generation bumped below is what
        // stops one already offered from reaching the next detector.
        detecting_.store(false, std::memory_order_relaxed);
        detector_.reset();
        annotator_.reset();
        tier_two_.reset();
        tier_two_decision_ = 0;

        // Every segment now looks at a different piece of spectrum, so the
        // window's history is a measurement of somewhere else and a slope
        // fitted across the retune is a slope through two bands.
        front_end_.reset();
        have_front_end_decision_ = false;
        last_front_end_decision_ = 0;

        // And every frame the sigid lane still holds is the old centre's.
        withdraw_detections_locked();
    }
}

void ServerImpl::reset_rds_for_vrx(engine::VrxId vrx, std::uint64_t epoch_target) {
    auto found = rds_routes_.find(vrx.value);
    if (found == rds_routes_.end()) {
        return;
    }

    // A companion's chunks carry the companion's epoch, so that is the one to
    // fence on. retune_rds_companion has already queued its retune, and a
    // source retune moved both.
    if (found->second->companion) {
        auto feed = engine_.vrx_status(found->second->vrx);
        if (!feed) {
            end_rds_for_vrx(vrx);
            return;
        }
        epoch_target = feed->tuning_epoch;
    }

    const std::shared_ptr<RdsRoute>& route = found->second;
    const std::scoped_lock held(route->lock);
    route->bits.reset();
    route->groups.reset();
    route->last_group_sample = 0;
    route->ta_changed_at = 0;
    route->ta_seen = false;
    route->last_ta = false;

    // AND THE FENCE, WHICH IS THE HALF THE CLEARING ABOVE DOES NOT DO.
    //
    // Engine::set_vrx_params queues a control op. The recording thread
    // applies it at the next block boundary and the frames already recorded
    // are still the old tuning and still in flight, so clearing here and
    // stopping would hand the old transmitter to a decoder that has just
    // been told it is on a new one. The result is not stale text, which a
    // client could at least distrust: it is the OLD station's PS and
    // RadioText assembled under the NEW tuning's first samples, which reads
    // as a successful decode of the station the client just tuned to.
    //
    // So the sample path is told to discard everything below the epoch the
    // caller read off the receiver after queueing the retune. That number
    // is VrxStatus::tuning_epoch, the graph's own count of retunes queued
    // for this receiver, and AudioChunk::tuning_epoch is the same count as
    // far as the recording thread has got, so the two are comparable by
    // construction. Two retunes in quick succession simply raise the target
    // twice and the tuning in between goes with the rest.
    //
    // NEVER LOWERED. Another session may have retuned this receiver in
    // between and read a higher number than this caller did; taking the
    // maximum keeps the fence at the latest request rather than reopening
    // it for a tuning somebody has already left.
    //
    // WHAT THIS FUNCTION USED TO BE, IN TWO STEPS. Until 2026-09-20 it was
    // the clearing alone, and the comment on setVrxParams said a retune
    // clears the decoder, which was true of the struct and false of the
    // stream. The fence that closed that COUNTED resets here and took one
    // off per observed change of chunk epoch in the sample path, which two
    // retunes in one control drain left permanently armed. RdsRoute::
    // epoch_target has that failure in full and why a comparison cannot
    // have it.
    route->epoch_target = std::max(route->epoch_target, epoch_target);

    // The fault is NOT cleared. A retune cannot change the audio rate or the
    // channel count: both are shape, and Graph::set_vrx_params refuses a
    // retune that changes the shape rather than applying it, so a receiver
    // that delivered the wrong thing once will deliver it again.
}

bool ServerImpl::runs_unthrottled(const engine::Engine& engine) {
    const engine::SourcePacing pacing = engine.source_pacing();
    return pacing.demand && pacing.paced_by == 0.0;
}

bool ServerImpl::source_unthrottled() const { return runs_unthrottled(engine_); }

engine::AudioSink ServerImpl::lane_sink(std::shared_ptr<DecodeLane> lane,
                                        std::shared_ptr<const LaneWork> work) {
    // A decode lane's sink: copy, queue, return. Whether a full lane drops or
    // waits is asked per chunk, because a file's pace can change while it
    // plays. The engine outlives every sink it holds, so the pointer is safe
    // for as long as this callable can be called.
    return [work = std::move(work), lane = std::move(lane),
            eng = &engine_](const engine::AudioChunk& chunk) -> Status {
        static_cast<void>(lane->post(work, chunk, runs_unthrottled(*eng)));
        return {};
    };
}

void ServerImpl::drain_lane(const std::shared_ptr<DecodeLane>& lane) {
    // A second: far past the few chunks a lane keeping up holds, and short
    // enough that a lane which has fallen behind a radio does not stall every
    // client's delivery for longer than that. DecodeLane::drain has why the
    // loop thread may wait on it at all.
    constexpr auto kLimit = std::chrono::seconds(1);
    if (lane != nullptr) {
        static_cast<void>(lane->drain(kLimit));
    }
}

void ServerImpl::offer_to_sigid(const engine::SpectrumFrame& frame) {
    // The completion thread. See THE SIGID LANE on the members.
    const bool may_shed = !source_unthrottled();
    DetectSlot* slot = nullptr;
    for (;;) {
        const std::uint64_t observed = detect_returned_.load(std::memory_order_acquire);
        if (detect_stopping_.load(std::memory_order_acquire)) {
            return;
        }
        if (detect_free_->read(std::span<DetectSlot*>(&slot, 1)) == 1) {
            break;
        }
        if (may_shed) {
            load_->detector_frames_shed.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        detect_returned_.wait(observed, std::memory_order_acquire);
    }

    slot->copy.assign(frame);
    slot->generation = detect_generation_.load(std::memory_order_acquire);
    slot->may_shed = may_shed;

    // Cannot fail: the ring holds as many as there are slots.
    static_cast<void>(detect_ready_->write(std::span<DetectSlot* const>(&slot, 1)));
    detect_signal_.fetch_add(1, std::memory_order_release);
    detect_signal_.notify_one();
}

void ServerImpl::run_sigid() {
    describe_this_thread(L"revenant sigid", ThreadClass::SigId);
    for (;;) {
        const std::uint64_t observed = detect_signal_.load(std::memory_order_acquire);
        if (detect_stopping_.load(std::memory_order_acquire)) {
            return;
        }
        DetectSlot* slot = nullptr;
        if (detect_ready_->read(std::span<DetectSlot*>(&slot, 1)) == 0) {
            detect_signal_.wait(observed, std::memory_order_acquire);
            continue;
        }
        sigid_consume(*slot);
        static_cast<void>(detect_free_->write(std::span<DetectSlot* const>(&slot, 1)));
        detect_returned_.fetch_add(1, std::memory_order_release);
        detect_returned_.notify_all();
    }
}

void ServerImpl::sigid_consume(const DetectSlot& slot) {
    if (slot.may_shed && !detect_budget_.may_start(engine::load_clock_ns())) {
        load_->detector_frames_shed.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const std::uint64_t cpu_began = this_thread_cpu_ns();

    // This decision's spurs, handed to the engine after detect_lock_ is let
    // go: Engine::set_spurs takes the engine's lifecycle lock, which a retune
    // holds while it comes here for detect_lock_.
    std::optional<std::vector<dsp::Hertz>> spurs;
    std::vector<dsp::Hertz> spurs_withdrawn;
    dsp::Hertz spur_centre = 0;
    {
        std::scoped_lock held(detect_lock_);
        if (!detector_.has_value() ||
            slot.generation != detect_generation_.load(std::memory_order_relaxed)) {
            // From before the detector was last thrown away: a different
            // centre, a different source, or a server stopping.
            return;
        }

        load_->detector_frames.fetch_add(1, std::memory_order_relaxed);
        Status fed;
        {
            const engine::LoadTimer timed(load_->detector_ns, &load_->detector_max_ns);
            fed = detector_->consume(slot.copy.frame());
        }
        if (!fed) {
            // Recorded and switched off rather than returned. See the note at
            // the top: a track list is not a reason to end the run.
            detecting_.store(false, std::memory_order_relaxed);
            detector_fault_ = fed.error().message;
            publish_detections_locked();
            return;
        }
        observe_front_end();

        // Once per decision, after it: the answers land on the tracks that
        // decision published and the schedule reads them. A refusal is dropped
        // for the reason the consume() refusal is recorded rather than
        // returned: a full request ring is not a reason to end the run, and
        // TierTwoStats counts it.
        const dsp::SampleIndex decided = detector_->last_decision();
        if (tier_two_.has_value() && decided != tier_two_decision_) {
            tier_two_decision_ = decided;
            const engine::LoadTimer timed(load_->tier_two_ns);

            // Set at every step rather than when a client asks, so a TierTwo
            // rebuilt across a retune picks the watch up again by itself.
            tier_two_->set_speech_watch(engine::load_clock_ns() <
                                        speech_wanted_until_ns_.load(std::memory_order_relaxed));
            static_cast<void>(tier_two_->step(*detector_, engine_));
        }
        if (decided != published_decision_) {
            published_decision_ = decided;
            if (annotator_.has_value()) {
                annotator_->observe(detector_->tracks(),
                                    detector_->config().confidence_threshold);
            }
            advance_decoded_annotations();
            publish_detections_locked();

            // Kept here as well as in the detector, which a retune rebuilds:
            // the memory is what sees an offset survive one.
            spur_book_ = detector_->spur_book();
            const dsp::Hertz centre = detector_->config().source_center;
            spurs.emplace();
            spur_centre = centre;
            for (const detect::Track& track : detector_->tracks()) {
                if (track.spur) {
                    spurs->push_back(track.center - centre);
                }
            }
            for (const dsp::Hertz gone : detector_->withdrawn_spurs()) {
                spurs_withdrawn.push_back(gone - centre);
            }
        }
    }
    if (spurs.has_value()) {
        // Refused by an engine without the stage, which has nothing to cancel
        // them with, and for a list measured before a retune, which the next
        // detector replaces.
        static_cast<void>(engine_.set_spurs(*spurs, spurs_withdrawn, spur_centre));
    }

    // THE BUDGET, on a source running on a clock and not otherwise: an
    // unthrottled replay has no realtime to protect and wants every frame.
    if (slot.may_shed) {
        detect_budget_.charge(this_thread_cpu_ns() - cpu_began, engine::load_clock_ns());
    }
}

void ServerImpl::publish_detections_locked() {
    // detect_lock_ is held. What a poll and sourceStats answer from until the
    // next decision.
    auto next = std::make_shared<Published>();
    if (detector_.has_value()) {
        const std::span<const detect::Track> tracks = detector_->tracks();

        // ONE DETECTION PER EMITTER where tier two runs. A talker on AM or FM
        // is several spectral lines to the detector, five on AM and up to
        // eleven on NFM at 30 dB in docs/detection.md's voice survey, and tier
        // two already probes them as one emitter and records one answer on
        // every line. Publishing the lines drew one bracket for each of them,
        // all with the same label. detect::fold_emitters says what the one detection
        // carries. The emitters are this decision's: step() ran on these
        // tracks just before, under the same lock.
        if (tier_two_.has_value()) {
            const std::vector<detect::TierTwoEmitter> emitters = tier_two_->emitters();
            next->all.tracks = detect::fold_emitters(tracks, emitters);
        } else {
            next->all.tracks.assign(tracks.begin(), tracks.end());
        }
        next->all.decisions = detector_->stats().decisions;
        next->all.last_decision = detector_->last_decision();
        next->all.total = static_cast<std::uint32_t>(next->all.tracks.size());
        next->all.threshold_db = detector_->config().detection_threshold_db;
        next->all.hold_seconds = detector_->config().bootstrap_hold_seconds;
        if (next->all.decisions > 0) {
            next->all.noise_floor_dbfs = span_noise_floor_db(detector_->noise_floor());
        }
        next->front_end = front_end_.observation();
    }
    next->fault = detector_fault_;
    std::shared_ptr<const Published> old;
    {
        const std::scoped_lock held(published_lock_);
        old = std::exchange(published_, std::move(next));
    }
    // `old` goes here, outside the lock, and on this thread rather than the
    // loop's unless the loop still holds a copy of it.
}

void ServerImpl::withdraw_detections_locked() {
    // detect_lock_ is held. The detector has just been thrown away.
    detect_generation_.fetch_add(1, std::memory_order_acq_rel);
    published_decision_ = 0;
    std::shared_ptr<const Published> old;
    {
        const std::scoped_lock held(published_lock_);
        old = std::exchange(published_, nullptr);
    }
}

Status ServerImpl::start_lanes(const ServerOptions& options) {
    if (!(options.detector_cpu_budget > 0.0) || options.detector_cpu_budget > 1.0) {
        return fail(std::format("the detector's CPU budget is a fraction of one core above zero "
                                "and at most one, asked for {}",
                                options.detector_cpu_budget));
    }
    if (options.decode_lanes == 0) {
        return fail("a server needs at least one decode lane: every decoder runs on one");
    }
    // A quarter of a second of burst: a few dozen frames at the rates
    // docs/rpc.md measured.
    detect_budget_ = engine::CpuBudget(options.detector_cpu_budget, 250'000'000);

    // Four slots: one being filled, two waiting and one being consumed is
    // more than a lane keeping up ever holds, and a lane that is not keeping
    // up sheds rather than queueing, so more would only be older frames.
    constexpr std::size_t kDetectSlots = 4;
    auto ready = engine::SpscRing<DetectSlot*>::create(kDetectSlots);
    if (!ready) {
        return std::unexpected(with_context(ready.error(), "the sigid lane's queue"));
    }
    auto free = engine::SpscRing<DetectSlot*>::create(kDetectSlots);
    if (!free) {
        return std::unexpected(with_context(free.error(), "the sigid lane's free list"));
    }
    detect_ready_ = std::move(*ready);
    detect_free_ = std::move(*free);
    for (std::size_t i = 0; i < kDetectSlots; ++i) {
        detect_slots_.push_back(std::make_unique<DetectSlot>());
        DetectSlot* slot = detect_slots_.back().get();
        static_cast<void>(detect_free_->write(std::span<DetectSlot* const>(&slot, 1)));
    }
    try {
        detect_thread_ = std::thread([this] { run_sigid(); });
    } catch (const std::system_error& error) {
        return fail(std::format("could not start the sigid lane: {}", error.what()),
                    error.code().value());
    }

    for (std::uint32_t i = 0; i < options.decode_lanes; ++i) {
        auto lane = DecodeLane::create(std::format(L"revenant decode {}", i));
        if (!lane) {
            return std::unexpected(with_context(lane.error(), "starting the decode lanes"));
        }
        lanes_.push_back(std::shared_ptr<DecodeLane>(std::move(*lane)));
    }
    for (std::uint32_t i = 0; i < options.decode_lanes; ++i) {
        auto lane = DecodeLane::create(std::format(L"revenant events {}", i), ThreadClass::Display);
        if (!lane) {
            return std::unexpected(with_context(lane.error(), "starting the event lanes"));
        }
        event_lanes_.push_back(std::shared_ptr<DecodeLane>(std::move(*lane)));
    }
    return {};
}

void ServerImpl::stop_sigid() {
    detect_stopping_.store(true, std::memory_order_release);
    detect_signal_.fetch_add(1, std::memory_order_release);
    detect_signal_.notify_all();
    detect_returned_.fetch_add(1, std::memory_order_release);
    detect_returned_.notify_all();
    if (detect_thread_.joinable()) {
        detect_thread_.join();
    }
}

Status ServerImpl::on_frame(const engine::SpectrumFrame& frame) {
    // The engine's completion thread. It touches no capability and it never
    // waits on the loop thread, which is serving every other client and owes
    // this thread nothing.

    // Before every early return below, because the detector integrates over
    // about a second and a frame skipped here is energy it never sees. What
    // the subscribers wanted and what the detector needs are different
    // questions: a client can ask for every tenth frame and still expect the
    // track list to be built out of all of them.
    //
    // HANDED TO THE SIGID LANE AND NOT CONSUMED HERE. WHAT THIS USED TO DO:
    // take detect_lock_ and run consume(), the front-end monitor and tier
    // two's step inline, on this thread. See THE SIGID LANE on the members.
    // Time-shift: a replay frame is the past, and the detector tracks now.
    if (detecting_.load(std::memory_order_relaxed) && !frame.timeshift_replay) {
        offer_to_sigid(frame);
    }

    const auto subscribers = subscribers_.load(std::memory_order_relaxed);
    if (subscribers == 0) {
        return {};
    }

    const auto stride = stride_.load(std::memory_order_relaxed);
    if (stride > 1 && (frame.sequence % stride) != 0) {
        return {};
    }

    // Taken from the pool, and filled outside the lock. In the steady state
    // the buffer is one the loop thread finished with, so the bins are copied
    // into storage that already exists.
    std::unique_ptr<FrameCopy> buffer;
    {
        std::scoped_lock held(frame_lock_);
        if (!spare_.empty()) {
            buffer = std::move(spare_.back());
            spare_.pop_back();
        }
    }
    if (buffer == nullptr) {
        buffer = std::make_unique<FrameCopy>();
    }
    buffer->assign(frame);

    kj::Own<kj::CrossThreadPromiseFulfiller<void>> waker;
    {
        std::scoped_lock held(frame_lock_);
        if (pending_ != nullptr) {
            // The loop thread has not drained the previous frame, so the
            // whole fan-out is behind. Newest wins: for a waterfall the
            // freshest row is the one worth drawing, and queueing would put
            // the engine's whole frame rate behind a client that stalled.
            // server.h does that arithmetic.
            //
            // Charged once per live subscription, which is the count the loop
            // thread last published. It over-counts only when subscriptions
            // ask for different rates, since the everyNth filter that ran
            // above was the gcd of all of them rather than each one's own.
            frames_dropped_.fetch_add(subscribers, std::memory_order_relaxed);

            // Recycled, not released. Assigning over it would run the bins'
            // deallocation inside the lock the loop thread is waiting on.
            spare_.push_back(std::move(pending_));
        }
        pending_ = std::move(buffer);

        // Taken rather than borrowed, so a burst of frames rings the bell
        // once. The loop thread arms a fresh one each time round.
        waker = kj::mv(wakeup_);
    }

    if (waker.get() != nullptr) {
        waker->fulfill();
    }
    return {};
}

kj::Promise<void> ServerImpl::pump() {
    auto armed = kj::newPromiseAndCrossThreadFulfiller<void>();
    {
        std::scoped_lock held(frame_lock_);
        wakeup_ = kj::mv(armed.fulfiller);
    }

    // Arm, then drain, then wait. A frame handed over while no fulfiller was
    // armed sets the slot and rings nothing, so draining before arming would
    // leave it sitting there until the frame behind it arrived.
    //
    // All three kinds through one pump and one bell. A receiver's audio, its
    // passband and the span are produced by the same completion thread in
    // the same dispatch, so three pumps would be three wakeups for one batch
    // of work.
    drain();
    drain_passbands();
    drain_audio();
    drain_decoded();
    drain_transcripts();
    drain_plugin_commands();
    drain_trunk();  // P25 trunk following
    follow_engine_retunes();
    reap_signal_decoders();

    // Reconciled on the pump's own heartbeat, which is the spectrum's frame
    // rate while a source is open, and at most twice a second: often enough
    // that a receiver added or retuned is taken in before it says much, and
    // rarely enough that asking the engine about every receiver costs nothing.
    if (transcriber_ != nullptr) {
        const std::uint64_t now = engine::load_clock_ns();
        if (now - transcript_reconciled_ns_ >= kTranscriptReconcileNs) {
            transcript_reconciled_ns_ = now;
            reconcile_transcripts();
        }
    }

    return armed.promise.then([this]() { return pump(); });
}

void ServerImpl::drain() {
    std::unique_ptr<FrameCopy> frame;
    {
        std::scoped_lock held(frame_lock_);
        frame = std::exchange(pending_, nullptr);
    }
    if (frame == nullptr) {
        return;
    }

    fan_out(frame->frame());

    // Returned rather than dropped, so the completion thread's next copy has
    // storage waiting for it. Safe here because deliver() writes the bins
    // into the outgoing message before it issues the send, so nothing in
    // flight still refers to this buffer.
    std::scoped_lock held(frame_lock_);
    spare_.push_back(std::move(frame));
}

void ServerImpl::fan_out(const engine::SpectrumFrame& frame) {
    bool any_cancelled = false;
    for (const auto& subscription : subscriptions_) {
        if (subscription->cancelled) {
            any_cancelled = true;
            continue;
        }
        if (subscription->every_nth > 1 && (frame.sequence % subscription->every_nth) != 0) {
            // What this subscription asked for, so not a drop.
            continue;
        }
        if (subscription->in_flight) {
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        deliver(*subscription, frame);
    }

    if (any_cancelled) {
        drop_cancelled();
    }
}

void ServerImpl::deliver(Subscription& subscription, const engine::SpectrumFrame& frame) {
    // Sized up front so the frame lands in one segment. Left to discover the
    // list length itself, capnp grows the message a segment at a time and the
    // list is very nearly the whole message.
    const std::uint64_t words = (frame.power_db.size() + 1) / 2 + 32;
    auto request = subscription.receiver.frameRequest(capnp::MessageSize{words, 0});
    write_spectrum_frame(request.initFrame(), frame);

    subscription.in_flight = true;
    frames_sent_.fetch_add(1, std::memory_order_relaxed);

    auto node = subscription.weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [node]() {
            if (auto live = node.lock()) {
                live->in_flight = false;
            }
        },
        [node](kj::Exception&&) {
            // A receiver that threw or went away is not coming back, so the
            // subscription ends here rather than being retried every frame
            // for as long as the engine runs.
            if (auto live = node.lock()) {
                live->in_flight = false;
                live->cancelled = true;
            }
        }));
}

Status ServerImpl::on_passband_frame(const engine::PassbandFrame& frame) {
    // The engine's completion thread, the same one on_frame runs on. It
    // touches no capability and never waits on the loop thread.
    const std::uint32_t key = frame.vrx.value;

    std::unique_ptr<PassbandCopy> buffer;
    {
        std::scoped_lock held(frame_lock_);
        if (!passband_spare_.empty()) {
            buffer = std::move(passband_spare_.back());
            passband_spare_.pop_back();
        }
    }
    if (buffer == nullptr) {
        buffer = std::make_unique<PassbandCopy>();
    }
    buffer->assign(frame);

    kj::Own<kj::CrossThreadPromiseFulfiller<void>> waker;
    {
        std::scoped_lock held(frame_lock_);
        auto slot = passband_pending_.find(key);
        if (slot != passband_pending_.end() && slot->second != nullptr) {
            // Newest wins, within this receiver only. Charged as a drop for
            // the same reason the span's is: the client asked for a rate and
            // is not getting it.
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            passband_spare_.push_back(std::move(slot->second));
        }
        passband_pending_[key] = std::move(buffer);
        waker = kj::mv(wakeup_);
    }

    if (waker.get() != nullptr) {
        waker->fulfill();
    }
    return {};
}

void ServerImpl::drain_passbands() {
    // Moved out whole, so the loop thread fans out without holding the lock
    // the completion thread wants for its next copy.
    std::map<std::uint32_t, std::unique_ptr<PassbandCopy>> ready;
    {
        std::scoped_lock held(frame_lock_);
        ready.swap(passband_pending_);
    }
    if (ready.empty()) {
        return;
    }

    for (auto& entry : ready) {
        if (entry.second != nullptr) {
            fan_out_passband(entry.second->frame());
        }
    }

    // Returned rather than dropped, so the completion thread's next copy has
    // storage waiting for it. Safe here because deliver_passband writes the
    // bins into the outgoing message before it issues the send.
    std::scoped_lock held(frame_lock_);
    for (auto& entry : ready) {
        if (entry.second != nullptr) {
            passband_spare_.push_back(std::move(entry.second));
        }
    }
}

void ServerImpl::fan_out_passband(const engine::PassbandFrame& frame) {
    bool any_cancelled = false;
    for (const auto& node : passband_nodes_) {
        if (node->cancelled) {
            any_cancelled = true;
            continue;
        }
        if (node->vrx != frame.vrx) {
            continue;
        }
        if (node->every_nth > 1 && (frame.sequence % node->every_nth) != 0) {
            // What this subscription asked for, so not a drop.
            continue;
        }
        if (node->in_flight) {
            frames_dropped_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        deliver_passband(*node, frame);
    }

    if (any_cancelled) {
        std::vector<std::shared_ptr<PassbandNode>> gone;
        for (const auto& node : passband_nodes_) {
            if (node->cancelled) {
                gone.push_back(node);
            }
        }
        for (const auto& node : gone) {
            end_passband(node);
        }
    }
}

void ServerImpl::deliver_passband(PassbandNode& node, const engine::PassbandFrame& frame) {
    const std::uint64_t words = (frame.power_db.size() + 1) / 2 + 32;
    auto request = node.receiver.frameRequest(capnp::MessageSize{words, 0});
    write_passband_frame(request.initFrame(), frame);

    node.in_flight = true;
    frames_sent_.fetch_add(1, std::memory_order_relaxed);

    auto weak = node.weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [weak]() {
            if (auto live = weak.lock()) {
                live->in_flight = false;
            }
        },
        [weak](kj::Exception&&) {
            if (auto live = weak.lock()) {
                live->in_flight = false;
                live->cancelled = true;
            }
        }));
}

Status ServerImpl::add_passband(std::shared_ptr<PassbandNode> node) {
    const std::uint32_t key = node->vrx.value;

    // The engine is asked once per receiver, however many clients are
    // watching it. A second set_passband_sink would replace the first, which
    // would be silent and would take the other client's frames with it.
    auto existing = passband_sinks_.find(key);
    if (existing == passband_sinks_.end()) {
        std::scoped_lock held(sink_lock_);
        if (sink_closed_) {
            return fail("this server is stopping and will install no further sinks");
        }

        auto gate = gate_;
        const engine::VrxId which = node->vrx;
        Status installed = engine_.set_passband_sink(
            which, [gate, which](const engine::PassbandFrame& frame) -> Status {
                // The same gate the spectrum sink uses. A sink call already
                // running when stop() closes the gate finds the owner null
                // and returns rather than touching a dead server.
                std::scoped_lock owned(gate->lock);
                if (gate->owner == nullptr) {
                    return {};
                }
                return gate->owner->on_passband_frame(frame);
            });
        if (!installed) {
            return installed;
        }
        passband_sinks_[key] = 0;
    }

    passband_sinks_[key] += 1;
    passband_nodes_.push_back(std::move(node));
    return {};
}

void ServerImpl::end_passband(const std::shared_ptr<PassbandNode>& node) {
    const std::uint32_t key = node->vrx.value;
    node->cancelled = true;

    const auto before = passband_nodes_.size();
    std::erase(passband_nodes_, node);
    if (passband_nodes_.size() == before) {
        // Already ended. Cancelling twice is ordinary: a client can call
        // cancel and then drop the capability.
        return;
    }

    auto counted = passband_sinks_.find(key);
    if (counted == passband_sinks_.end()) {
        return;
    }
    if (counted->second > 1) {
        counted->second -= 1;
        return;
    }

    passband_sinks_.erase(counted);
    detach_passband_sink(node->vrx);
}

void ServerImpl::detach_passband_sink(engine::VrxId vrx) {
    // UNCONDITIONALLY, AND sink_lock_ IS NOT TAKEN FOR IT.
    //
    // WHAT THIS FUNCTION USED TO DO. It took sink_lock_, and when
    // sink_closed_ was set it returned without detaching and without
    // releasing the pending slot below, under a comment reading "stop() has
    // already taken every sink off". That is the one case in which stop()
    // has not. stop() sets sink_closed_ under sink_lock_ while the loop
    // thread is STILL RUNNING, and only walks passband_sinks_ after joining
    // it. end_passband is loop-thread only and erases this receiver's count
    // from that map BEFORE calling here. So a cancel, a dropped capability
    // or a removeVrx handled in the window between the flag and the join
    // erased the count, skipped the detach, and left stop()'s walk nothing
    // to find. The engine kept the sink for the rest of its own life with
    // no subscriber behind it, and a second server on the same engine saw
    // passband_frames climbing with nothing anywhere explaining it. An
    // ordinary shutdown with the Qt client's VFO pane open is that window.
    //
    // The identical defect was diagnosed and retracted in end_rds_for_vrx
    // four hundred lines above, in this file, and end_audio below carried
    // the third copy of it. All three detach unconditionally now.
    //
    // sink_closed_ answers a different question. It exists to stop a sink
    // being INSTALLED after stop() has decided which ones it will take off,
    // which is why add_passband checks it across the install. Taking one
    // off is always allowed and always right: stop() itself detaches after
    // setting the flag, and clearing a sink that is already clear is the
    // engine's own no-op.
    //
    // Asynchronous, so a frame recorded before this can still arrive. The
    // pending slot below is dropped for that reason rather than left to be
    // fanned out to a subscription nobody holds.
    static_cast<void>(engine_.set_passband_sink(vrx, {}));

    std::scoped_lock held(frame_lock_);
    auto slot = passband_pending_.find(vrx.value);
    if (slot != passband_pending_.end()) {
        if (slot->second != nullptr) {
            passband_spare_.push_back(std::move(slot->second));
        }
        passband_pending_.erase(slot);
    }
}

Status ServerImpl::on_audio_chunk(AudioRoute& route, const engine::AudioChunk& chunk) {
    // The engine's completion thread for a receiver's own audio and a decode
    // lane for a voice route, with route.lock held by what got here. It
    // touches no capability and never waits on the loop.
    if (chunk.channels == 0) {
        return {};
    }

    // THE LISTENER'S COPY, AND THE ONLY READER OF IT IN THIS FILE. A
    // subscription is somebody listening, so it is sent what the receiver
    // AGC made of the chunk; every decoder route, the RDS route and the
    // voice route below read `samples`, the receiver's output as the
    // demodulator made it. AudioChunk::heard says why there are two.
    if (!route.carries_voice()) {
        std::span<const float> heard = chunk.heard;
        bool open = chunk.squelch_open;
        if (route.signal != nullptr) {
            // The same frames at the same rate and channels, so no subscriber
            // is told of a change. The squelch judges the receiver's own
            // audio, so it does not close over a decoder that is locked.
            if (route.signal->mix(heard, chunk.channels, static_cast<std::uint32_t>(chunk.rate),
                                  open, route.signal_out)) {
                open = true;
            }
            heard = route.signal_out;
        }
        queue_audio(route, heard, chunk.start, static_cast<std::uint32_t>(chunk.rate),
                    static_cast<std::uint16_t>(chunk.channels), open);

        // Speech to text, copied to a lane and segmented there: this is the
        // completion thread. A full lane drops the chunk on a clocked source,
        // which the segmenter reads as a gap, as every decoder here does.
        if (route.tap_lane != nullptr && route.tap_work != nullptr) {
            static_cast<void>(
                route.tap_lane->post(route.tap_work, chunk, runs_unthrottled(engine_)));
        }
        return {};
    }

    // THE VOICE ROUTE. A stopped stream sends nothing more; the loop has been
    // woken to end its subscribers in words.
    if (!route.fault.empty()) {
        return {};
    }

    // The fence first, recorded whether the chunk is decoded or silenced,
    // exactly as on_decoded_chunk does it.
    route.epoch_reached = std::max(route.epoch_reached, chunk.tuning_epoch);

    const DecoderChunk in{
        .samples = chunk.samples,
        .channels = chunk.channels,
        .rate = chunk.rate,
        .start = chunk.start,
    };
    if (route.plugin_voice) {
        // Built on the first chunk at its rate, with the plugin that serves
        // the mode if one is loaded. None, or one that refused to open, is the
        // silent stream the owner asked for: no fault and no ended().
        if (route.plugin_stream == nullptr) {
            const PluginVoiceMode mode = *route.plugin_voice;
            std::unique_ptr<decode::Vocoder> vocoder;
            if (const decode::VocoderPluginSet* set = vocoders(); set != nullptr) {
                if (auto opened = set->open_for_mode(plugin_voice_mode_name(mode),
                                                     plugin_voice_unit_bits(mode));
                    opened && *opened) {
                    vocoder = std::move(**opened);
                }
            }
            auto made = PluginVoiceStream::create(mode, chunk.rate, std::move(vocoder));
            if (!made) {
                route.fault = made.error().message;
                wake_loop();
                return {};
            }
            route.plugin_stream = std::make_unique<PluginVoiceStream>(std::move(*made));
        }
        if (auto made = route.plugin_stream->process(in, route.discarding(), route.voice_out);
            !made) {
            route.fault = made.error().message;
            wake_loop();
            return {};
        }
        queue_audio(route, route.voice_out.samples, route.voice_out.start,
                    route.plugin_stream->out_rate(), 1, route.voice_out.voiced);
        feed_voice_tap(route, chunk, route.plugin_stream->out_rate());
        return {};
    }

    if (route.voice == nullptr) {
        auto made = P25AudioStream::create(chunk.rate);
        if (!made) {
            route.fault = made.error().message;
            wake_loop();
            return {};
        }
        route.voice = std::make_unique<P25AudioStream>(std::move(*made));
    }
    if (auto made = route.voice->process(in, route.discarding(), route.voice_out); !made) {
        route.fault = made.error().message;
        wake_loop();
        return {};
    }
    queue_audio(route, route.voice_out.samples, route.voice_out.start, kP25VoiceRateHz, 1,
                route.voice_out.voiced);
    feed_voice_tap(route, chunk, kP25VoiceRateHz);
    return {};
}

void ServerImpl::queue_audio(AudioRoute& route, std::span<const float> samples,
                             std::uint64_t start, std::uint32_t rate, std::uint16_t channels,
                             bool squelch_open) {
    if (channels == 0) {
        return;
    }
    const auto frames = static_cast<std::uint32_t>(samples.size() / channels);
    if (frames == 0) {
        return;
    }

    bool queued = false;
    for (const auto& node : route.nodes) {
        const std::scoped_lock held(node->lock);

        // The two-chunk floor, applied here because this is the first moment
        // the server knows what a chunk is. See the schema on subscribeAudio:
        // the length needs block_samples and the conversion from
        // milliseconds needs the receiver's audio rate, and EngineInfo
        // carries neither.
        //
        // WHY IT RUNS ON EVERY CHUNK AND NOT ONLY THE FIRST. This used to say
        // "because a retune is a remove and an add and the replacement can be
        // at another rate", which argues against itself: a remove ends this
        // subscription through end_audio_for_vrx and the node dies with it,
        // so no live AudioNode can ever see a second rate. Nothing else moves
        // one either, because Graph::set_vrx_params refuses a shape change in
        // place. The honest reason is that both inputs are already in hand on
        // this line and the arithmetic is two multiplies, so skipping it
        // would cost a "have I seen a chunk yet" flag to save nothing.
        // Recomputing an answer that cannot change is the cheap half of that
        // trade and it needs no state.
        const std::uint64_t depth =
            static_cast<std::uint64_t>(node->granted_millis) * rate / 1000U;
        const std::uint64_t floor = 2ULL * frames;
        node->buffer_frames = std::max(depth, floor);

        // From the FRONT, which is the oldest chunk not yet sent. Late audio
        // is worse than no audio when the point is to hear what the radio is
        // doing now, and front eviction is also what makes
        // framesDroppedBefore exact: the frames it discards lie precisely
        // between the last chunk this subscriber was sent and the next one.
        bool evicted = false;
        while (!node->queue.empty() &&
               node->queued_frames + frames > node->buffer_frames) {
            AudioChunkBuffer& oldest = node->queue.front();
            node->queued_frames -= oldest.frames;
            node->frames_dropped += oldest.frames;
            node->dropped_before += oldest.frames;
            evicted = true;
            if (node->spare.size() < kAudioSpareBuffers) {
                node->spare.push_back(std::move(oldest));
            }
            node->queue.pop_front();
        }

        // The edge rather than the frames. One two-second stall and four
        // hundred scattered hitches lose the same frames and sound nothing
        // alike.
        if (evicted && !node->dropping) {
            node->drop_events += 1;
        }
        node->dropping = evicted;

        AudioChunkBuffer buffer;
        if (!node->spare.empty()) {
            buffer = std::move(node->spare.back());
            node->spare.pop_back();
        }

        // assign rather than a fresh vector, so a recycled buffer copies the
        // samples without reaching the allocator.
        buffer.samples.assign(samples.begin(), samples.end());
        buffer.sample_index = start;
        buffer.frames = frames;
        buffer.rate = rate;
        buffer.channels = channels;
        buffer.squelch_open = squelch_open;

        node->queued_frames += frames;
        node->queue.push_back(std::move(buffer));
        queued = true;
    }

    if (!queued) {
        return;
    }

    // The same bell the two display streams ring, taken rather than borrowed
    // so a burst across several receivers wakes the loop once.
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> waker;
    {
        const std::scoped_lock held(frame_lock_);
        waker = kj::mv(wakeup_);
    }
    if (waker.get() != nullptr) {
        waker->fulfill();
    }
}

void ServerImpl::reset_audio_for_vrx(engine::VrxId vrx, std::uint64_t epoch_target) {
    auto found = audio_routes_.find(vrx.value);
    if (found == audio_routes_.end()) {
        return;
    }
    AudioRoute& route = *found->second;
    const std::scoped_lock held(route.lock);
    if (!route.carries_voice()) {
        // A receiver's own audio has no state here to clear: the engine
        // retunes the stage and the chunks say where they came from.
        return;
    }
    if (route.voice != nullptr) {
        route.voice->reset();
    }
    if (route.plugin_stream != nullptr) {
        route.plugin_stream->reset();
    }

    // Never lowered, on reset_rds_for_vrx's argument.
    route.epoch_target = std::max(route.epoch_target, epoch_target);
}

void ServerImpl::drain_audio() {
    // A voice route whose stream refused a chunk has stopped for good, and
    // its subscribers are told why rather than left on a silent stream.
    // Collected first and ended after the pass, for the reason `gone` is
    // below: ending mutates audio_routes_.
    std::vector<std::pair<engine::VrxId, std::string>> faulted;

    // Snapshotted under each route's lock and pumped outside it, so the
    // thread the audio arrives on is not held off for the length of a
    // fan-out.
    std::vector<std::shared_ptr<AudioNode>> ready;
    for (const auto& entry : audio_routes_) {
        const std::scoped_lock held(entry.second->lock);
        if (!entry.second->fault.empty() && !entry.second->fault_reported) {
            entry.second->fault_reported = true;
            faulted.emplace_back(engine::VrxId{entry.first}, entry.second->fault);
        }
        ready.insert(ready.end(), entry.second->nodes.begin(), entry.second->nodes.end());
    }
    for (const auto& [vrx, why] : faulted) {
        const std::string reason = "this receiver's P25 voice stream stopped: " + why;
        end_audio_for_vrx(vrx, kj::StringPtr(reason.c_str(), reason.size()));
    }

    std::vector<std::shared_ptr<AudioNode>> gone;
    for (const auto& node : ready) {
        if (node->cancelled) {
            gone.push_back(node);
            continue;
        }
        pump_audio(node);
    }

    // After the pass rather than during it, because end_audio mutates both
    // audio_routes_ and the node list this loop is walking.
    for (const auto& node : gone) {
        end_audio(node);
    }
}

void ServerImpl::pump_audio(const std::shared_ptr<AudioNode>& node) {
    // One chunk in flight per subscription, which is the same rule the
    // display streams use and means something different here. There it is
    // the whole of the backpressure and a frame arriving during one is
    // dropped. Here it is only the wire's own serialisation: a chunk that
    // arrives while this is true is QUEUED, and the depth is what decides
    // whether anything is lost.
    if (node->cancelled || node->in_flight || sends_ == nullptr) {
        return;
    }

    AudioChunkBuffer buffer;
    std::uint64_t dropped_before = 0;
    {
        const std::scoped_lock held(node->lock);
        if (node->queue.empty()) {
            return;
        }
        buffer = std::move(node->queue.front());
        node->queue.pop_front();
        node->queued_frames -= buffer.frames;
        dropped_before = node->dropped_before;
        node->dropped_before = 0;
        node->frames_sent += buffer.frames;
    }

    // WRITTEN HERE AND NOT IN core/rpc/convert.cpp, WHICH IS THE ONE PLACE
    // THIS FILE DEPARTS FROM THAT RULE
    //
    // The rule exists because a spectrum frame crosses as an
    // engine::SpectrumFrame and a conversion belongs where both sides are
    // visible. An audio chunk does not: engine::AudioChunk::samples is valid
    // only for the duration of the sink call, so by the time a chunk reaches
    // the wire it is an AudioChunkBuffer this file owns, queued and
    // reordered against other chunks, and framesDroppedBefore is this
    // subscription's own accounting rather than anything the engine said. A
    // convert.cpp function would take seven loose arguments and convert
    // nothing.
    //
    // Sized up front so the samples land in one segment. Two floats to a
    // word, plus room for the six scalars and the struct itself.
    const std::uint64_t words = (buffer.samples.size() + 1) / 2 + 32;
    auto request = node->receiver.chunkRequest(capnp::MessageSize{words, 0});
    auto out = request.initChunk();
    auto samples = out.initSamples(static_cast<unsigned>(buffer.samples.size()));
    for (unsigned i = 0; i < samples.size(); ++i) {
        samples.set(i, buffer.samples[i]);
    }
    out.setSampleRate(buffer.rate);
    out.setChannelCount(buffer.channels);
    out.setSampleIndex(buffer.sample_index);
    out.setFramesDroppedBefore(dropped_before);
    out.setSquelchOpen(buffer.squelch_open);

    node->in_flight = true;

    auto weak = node->weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [this, weak]() {
            // Straight on to the next one rather than waiting for the engine
            // to ring again. A subscriber that has just come back from a
            // stall has a backlog, and draining it at the production rate
            // would keep it exactly as far behind as the stall left it.
            if (auto live = weak.lock()) {
                live->in_flight = false;
                pump_audio(live);
            }
        },
        [this, weak](kj::Exception&& failure) {
            // A receiver that threw or went away is not coming back, so the
            // subscription ends here rather than being retried.
            //
            // WHAT THIS COMMENT USED TO SAY: "and with no ended() call: the
            // capability it would travel on is the one that failed." That
            // is true of one of the two failures and false of the other,
            // and the difference is the whole of whether the client ever
            // learns. DISCONNECTED is the connection going, and there is
            // nothing left to send on. Anything else is this RECEIVER
            // throwing on this one call, which says nothing about the
            // connection: the client is still there, still holding a
            // subscription that has silently stopped delivering, and
            // AudioSubscription::stats then refuses. The silence was the
            // heavier half of that, so the reason travels back on the same
            // capability in the case where it can arrive.
            auto live = weak.lock();
            if (live == nullptr) {
                return;
            }
            live->in_flight = false;
            live->cancelled = true;
            if (failure.getType() == kj::Exception::Type::DISCONNECTED) {
                return;
            }
            send_audio_ended(live,
                             kj::str("this receiver failed the chunk call, so the "
                                     "subscription was ended: ",
                                     failure.getDescription()));
        }));

    // Recycled only now, after the samples are in the outgoing message, so
    // nothing in flight still refers to this buffer.
    const std::scoped_lock held(node->lock);
    if (node->spare.size() < kAudioSpareBuffers) {
        node->spare.push_back(std::move(buffer));
    }
}

Status ServerImpl::add_audio(std::shared_ptr<AudioNode> node, const engine::VrxStatus& status) {
    auto route = ensure_audio_route(node->vrx, status);
    if (!route) {
        return std::unexpected(route.error());
    }
    const std::scoped_lock held((*route)->lock);
    (*route)->nodes.push_back(std::move(node));
    return {};
}

// The route for a receiver, made and its sink attached when there is none.
// Shared by a subscriber and by speech to text, either of which keeps it.
Expected<std::shared_ptr<AudioRoute>> ServerImpl::ensure_audio_route(
    engine::VrxId vrx, const engine::VrxStatus& status) {
    const std::uint32_t key = vrx.value;

    auto existing = audio_routes_.find(key);
    if (existing == audio_routes_.end()) {
        const std::scoped_lock held(sink_lock_);
        if (sink_closed_) {
            return fail("this server is stopping and will install no further sinks");
        }

        auto route = std::make_shared<AudioRoute>();
        route->owner = this;

        // Fixed for the life of the route, because the engine never changes a
        // receiver's demodulator in place. The fence starts where the
        // receiver is, on start_rds's argument.
        route->p25_voice = status.params.demod == engine::Demod::P25p1;
        if (status.params.demod == engine::Demod::Dstar) {
            route->plugin_voice = PluginVoiceMode::Dstar;
        } else if (status.params.demod == engine::Demod::Dmr) {
            route->plugin_voice = PluginVoiceMode::Dmr;
        }
        route->epoch_target = status.tuning_epoch;
        if (const auto slot = signal_slots_.find(key);
            slot != signal_slots_.end() && !route->carries_voice()) {
            route->signal = slot->second.run;
        }

        // attach rather than set, which is the whole point of the seam in
        // core/engine/engine.h: a recording or a loudspeaker already on this
        // receiver keeps its audio, and this server's sink joins it.
        // A voice route decodes, so it runs on a decode lane; a receiver's
        // own audio is a copy into a queue and stays on the completion
        // thread, where it costs less than the hand-off would.
        engine::AudioSink sink;
        if (route->carries_voice()) {
            route->lane = pick_lane();
            sink = lane_sink(route->lane, std::make_shared<const LaneWork>(
                [route, load = load_](const engine::AudioChunk& chunk) {
                    const engine::LoadTimer timed(load->voice_ns);
                    load->voice_chunks.fetch_add(1, std::memory_order_relaxed);
                    const std::scoped_lock owned(route->lock);
                    if (route->owner != nullptr) {
                        static_cast<void>(route->owner->on_audio_chunk(*route, chunk));
                    }
                }));
        } else {
            sink = [route, load = load_](const engine::AudioChunk& chunk) -> Status {
                const engine::LoadTimer timed(load->audio_ns);
                const std::scoped_lock owned(route->lock);
                if (route->owner == nullptr) {
                    return {};
                }
                return route->owner->on_audio_chunk(*route, chunk);
            };
        }
        auto attached = engine_.attach_audio_sink(vrx, std::move(sink));
        if (!attached) {
            return std::unexpected(attached.error());
        }

        route->sink = *attached;
        existing = audio_routes_.emplace(key, std::move(route)).first;
    }
    return existing->second;
}

// Takes a route off once nothing holds it. Loop thread.
void ServerImpl::retire_audio_route(engine::VrxId vrx) {
    auto found = audio_routes_.find(vrx.value);
    if (found == audio_routes_.end()) {
        return;
    }
    {
        const std::scoped_lock held(found->second->lock);
        if (!found->second->nodes.empty() || found->second->tap != nullptr) {
            return;
        }
    }
    auto route = found->second;
    audio_routes_.erase(found);

    // Unconditionally and without sink_lock_, for the reason end_audio gives.
    static_cast<void>(engine_.detach_audio_sink(vrx, route->sink));
    const std::scoped_lock owned(route->lock);
    route->owner = nullptr;
}

void ServerImpl::end_audio(const std::shared_ptr<AudioNode>& node) {
    node->cancelled = true;

    auto found = audio_routes_.find(node->vrx.value);
    if (found == audio_routes_.end()) {
        return;
    }

    bool last = false;
    {
        const std::scoped_lock held(found->second->lock);
        const auto before = found->second->nodes.size();
        std::erase(found->second->nodes, node);
        if (found->second->nodes.size() == before) {
            // Already ended. Cancelling twice is ordinary: a client can call
            // cancel and then drop the capability.
            return;
        }

        // A route being transcribed stays, with nobody listening to it.
        last = found->second->nodes.empty() && found->second->tap == nullptr;
    }
    if (!last) {
        return;
    }

    auto route = found->second;
    audio_routes_.erase(found);

    // UNCONDITIONALLY, AND sink_lock_ IS NOT TAKEN FOR IT. The third copy of
    // the shape end_rds_for_vrx retracts at length and detach_passband_sink
    // retracts again: the route is erased from audio_routes_ on the line
    // above, this is loop-thread only, and stop() sets sink_closed_ while
    // the loop is still running and walks audio_routes_ only after joining
    // it. A cancel in that window erased the route, skipped the detach and
    // left stop()'s walk nothing to find, so the engine carried a decoderless
    // audio sink for the rest of its life.
    //
    // WHAT THE COMMENT INSIDE THE BRANCH USED TO SAY: "the only failures are
    // a receiver the graph no longer knows, which is the ordinary teardown
    // order, and a token already detached, which stop() would have done."
    // The second half was false of the one window the branch covered. Inside
    // `!sink_closed_` stop() has not run, so it cannot have detached
    // anything, and the discard was being justified by a case the guard had
    // just excluded. Both halves are true now that the call is unconditional,
    // which is the reason the return value is still discarded.
    static_cast<void>(engine_.detach_audio_sink(node->vrx, route->sink));

    // Closed last, and it waits for a sink call that is already running. The
    // detach above is asynchronous, so a dispatch recorded before it can
    // still arrive; its node list is empty by then, so it queues nothing
    // either way.
    const std::scoped_lock owned(route->lock);
    route->owner = nullptr;
}

void ServerImpl::send_audio_ended(const std::shared_ptr<AudioNode>& node,
                                  kj::StringPtr reason) {
    // Best effort, which the schema says rather than promises. A server
    // whose loop has already stopped has no sends_ to put this on, and a
    // send that fails is dropped: the capability this would travel on is
    // the one the client would have to be holding for the answer to reach
    // it anyway.
    if (node->ended_sent || sends_ == nullptr) {
        return;
    }
    node->ended_sent = true;
    auto request = node->receiver.endedRequest();
    request.setReason(reason);
    sends_->add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
}

void ServerImpl::end_audio_for_vrx(engine::VrxId vrx, kj::StringPtr reason) {
    auto found = audio_routes_.find(vrx.value);
    if (found == audio_routes_.end()) {
        return;
    }

    std::vector<std::shared_ptr<AudioNode>> nodes;
    {
        const std::scoped_lock held(found->second->lock);
        nodes = found->second->nodes;
    }

    for (const auto& node : nodes) {
        // Never for a cancel the client asked for, which is the check
        // send_audio_ended deliberately does not make: this path reaches
        // nodes the client is still using, where the delivery-failure path
        // reaches one it has already lost.
        if (!node->cancelled) {
            send_audio_ended(node, reason);
        }
        end_audio(node);
    }

    // And speech to text on it, whose last utterance is closed and sent on:
    // the receiver going is the end of what it was hearing.
    detach_tap(vrx, true);
}

// ---------------------------------------------------------------------------
// Decoded messages
// ---------------------------------------------------------------------------

void ServerImpl::wake_loop() {
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> waker;
    {
        const std::scoped_lock held(frame_lock_);
        waker = kj::mv(wakeup_);
    }
    if (waker.get() != nullptr) {
        waker->fulfill();
    }
}

void ServerImpl::on_decoded_chunk(DecodeRoute& route, const engine::AudioChunk& chunk) {
    if (!route.fault.empty()) {
        return;
    }

    // The retune fence, asked before anything else and recorded whether the
    // chunk is decoded or discarded, exactly as decode_rds_chunk does it.
    route.epoch_reached = std::max(route.epoch_reached, chunk.tuning_epoch);
    if (route.discarding()) {
        ++route.chunks_discarded;
        return;
    }

    const DecoderChunk in{
        .samples = chunk.samples,
        .channels = chunk.channels,
        .rate = chunk.rate,
        .start = chunk.start,
    };
    if (in.frames() == 0) {
        return;
    }

    if (route.decoder == nullptr) {
        auto made = route.spec.make(DecoderBuild{.rate = chunk.rate, .mode = route.mode});
        if (!made) {
            route.fault = made.error().message;
            wake_loop();
            return;
        }
        route.decoder = std::move(*made);
        route.rate = static_cast<std::uint32_t>(chunk.rate);
    }

    route.scratch.clear();
    if (auto consumed = route.decoder->consume(in, route.scratch); !consumed) {
        route.fault = consumed.error().message;
        wake_loop();
        return;
    }
    const bool images = !route.decoder->image_events().empty();
    if (route.scratch.empty() && !images) {
        return;
    }
    enqueue_decoded(route);
    enqueue_images(route);
    wake_loop();
}

void ServerImpl::enqueue_images(DecodeRoute& route) {
    if (route.decoder == nullptr) {
        return;
    }
    std::vector<DecodedImageEvent>& events = route.decoder->image_events();
    if (events.empty()) {
        return;
    }
    for (DecodedImageEvent& event : events) {
        event.vrx = route.vrx.value;
        event.decoder = std::string(route.spec.name);
        for (const auto& node : route.nodes) {
            if (node->forward) {
                continue;
            }
            const std::scoped_lock held(node->lock);
            while (node->image_queue.size() >= kDecodedImageQueueDepth) {
                node->image_queue.pop_front();
                ++node->image_dropped_before;
            }
            node->image_queue.push_back(event);
        }
    }
    events.clear();
}

void ServerImpl::enqueue_decoded(DecodeRoute& route) {
    for (DecodedMessage& message : route.scratch) {
        message.vrx = route.vrx.value;
        message.sequence = route.sequence++;
        note_decoded(route, message);
        for (const auto& node : route.nodes) {
            if (node->forward) {
                node->forward(message);
                continue;
            }
            const std::scoped_lock held(node->lock);
            // From the front, on audio's argument: the oldest message is the
            // one a subscriber that fell behind is least likely to still
            // want, and front eviction is what makes droppedBefore exact.
            while (node->queue.size() >= kDecodedQueueDepth) {
                node->queue.pop_front();
                ++node->dropped_before;
                ++node->messages_dropped;
            }
            node->queue.push_back(message);
        }
    }
}

void ServerImpl::note_decoded(const DecodeRoute& route, const DecodedMessage& message) {
    // A retune's leftovers are the tuning the client left, and the route
    // already drops them; with no writer there are no samples to note.
    if (route.discarding() || message.sample_rate == 0 || message.fields.empty()) {
        return;
    }
    const std::optional<dsp::SampleIndex> now = engine_.capture_stream_index();
    if (!now.has_value()) {
        return;
    }

    capture::DecodeAnnotator::Sighting sighting{
        .vrx = route.vrx.value,
        .decoder = std::string(route.spec.name),
        .fields = {},
        .end_index = *now,
        .span_samples = 0,
        .freq_lower_hz = route.freq_lower_hz,
        .freq_upper_hz = route.freq_upper_hz,
    };
    sighting.fields.reserve(message.fields.size());
    for (const DecodedField& field : message.fields) {
        sighting.fields.emplace_back(field.key, decoded_text(field));
    }

    const std::scoped_lock held(decode_annotator_lock_);
    if (!decode_annotator_.has_value()) {
        // At the stream's rate, read here rather than at open because capture
        // starts with run(); the rate does not change while a stream runs.
        const double source_rate = static_cast<double>(engine_.info().source_rate);
        if (source_rate <= 0.0) {
            return;
        }
        decode_annotator_.emplace(
            static_cast<std::uint64_t>(source_rate * kDecodeAnnotationGapSeconds),
            [this](std::uint64_t start, const capture::Annotation& annotation) {
                engine_.add_capture_annotation(start, annotation, std::nullopt);
            });
        decode_annotator_rate_ = source_rate;
    }
    const double receiver_samples = static_cast<double>(message.end_sample - message.start_sample);
    sighting.span_samples = static_cast<std::uint64_t>(
        receiver_samples / static_cast<double>(message.sample_rate) * decode_annotator_rate_);
    decode_annotator_->observe(sighting);
}

void ServerImpl::close_decoded_annotations(engine::VrxId vrx) {
    const std::scoped_lock held(decode_annotator_lock_);
    if (decode_annotator_.has_value()) {
        decode_annotator_->close_vrx(vrx.value);
    }
}

void ServerImpl::advance_decoded_annotations() {
    const std::optional<dsp::SampleIndex> now = engine_.capture_stream_index();
    if (!now.has_value()) {
        return;
    }
    const std::scoped_lock held(decode_annotator_lock_);
    if (decode_annotator_.has_value()) {
        decode_annotator_->advance(*now);
    }
}

void ServerImpl::finish_decoded_annotations() {
    const std::scoped_lock held(decode_annotator_lock_);
    if (decode_annotator_.has_value()) {
        decode_annotator_->finish();
        decode_annotator_.reset();
    }
}

Status ServerImpl::add_decoded(std::shared_ptr<DecodedNode> node,
                               const engine::VrxStatus& status, const DecoderSpec& spec) {
    auto key = std::make_pair(node->vrx.value, node->decoder);
    auto existing = decode_routes_.find(key);
    if (existing == decode_routes_.end()) {
        // Across the attach and not merely checked before it, for the reason
        // start_rds gives.
        const std::scoped_lock held(sink_lock_);
        if (sink_closed_) {
            return fail("this server is stopping and will install no further sinks");
        }

        auto route = std::make_shared<DecodeRoute>(node->vrx, spec, status.params.demod);
        route->owner = this;

        // The fence starts where the receiver is, on start_rds's argument: a
        // decoder attached to a receiver retuned nine times must not accept a
        // chunk stamped with an older tuning.
        route->epoch_target = status.tuning_epoch;

        route->lane = pick_event_lane();
        std::tie(route->freq_lower_hz, route->freq_upper_hz) =
            decoded_passband(engine_.info(), status);
        route->work = std::make_shared<const LaneWork>(
            [route_ptr = route.get(), load = load_](const engine::AudioChunk& chunk) {
                const engine::LoadTimer timed(load->decode_ns);
                load->decode_chunks.fetch_add(1, std::memory_order_relaxed);
                const std::scoped_lock owned(route_ptr->lock);
                if (route_ptr->owner != nullptr) {
                    route_ptr->owner->on_decoded_chunk(*route_ptr, chunk);
                }
            });

        // One sink, and so one lane job, per receiver per lane, shared by
        // every decoder on that receiver pinned to that lane. With a sink per
        // decoder, usb auto put about twenty jobs on a lane for every chunk,
        // and the lane's 512 jobs held under a second: an FT8 slot decode
        // blocking for 700 ms overflowed it and every decoder there lost
        // chunks. See issue 10.
        const auto fan_key = std::make_pair(node->vrx.value, route->lane.get());
        auto fan = decode_fanouts_.find(fan_key);
        if (fan == decode_fanouts_.end()) {
            auto made = std::make_shared<DecodeFanout>();
            auto attached = engine_.attach_audio_sink(
                node->vrx,
                lane_sink(route->lane,
                          std::make_shared<const LaneWork>(
                              [made](const engine::AudioChunk& chunk) { made->run(chunk); })));
            if (!attached) {
                return std::unexpected(attached.error());
            }
            made->sink = *attached;
            fan = decode_fanouts_.emplace(fan_key, std::move(made)).first;
        }
        fan->second->add(route->work, route);
        route->fanout = fan->second;
        existing = decode_routes_.emplace(std::move(key), std::move(route)).first;
    }

    const std::scoped_lock held(existing->second->lock);
    existing->second->nodes.push_back(std::move(node));
    return {};
}

Expected<dsp::SampleRate> ServerImpl::add_wideband_decoded(std::shared_ptr<DecodedNode> node,
                                                          const DecoderSpec& spec,
                                                          dsp::Hertz offset) {
    if (spec.wideband_rate <= 0) {
        return fail(std::format("the {} decoder reads a receiver, not a wideband tap; attach "
                                "it with subscribeDecoded",
                                spec.name));
    }
    const engine::EngineInfo info = engine_.info();
    if (info.source_rate <= 0) {
        return fail("subscribeWidebandDecoded needs an open source: the tap is built for the "
                    "source's rate and sample format");
    }
    if (info.source_rate < spec.wideband_rate) {
        return fail(std::format(
            "the {} decoder needs at least {} S/s and the open source delivers {} S/s; open "
            "the source at a higher rate",
            spec.name, spec.wideband_rate, info.source_rate));
    }
    // The largest whole decimation that keeps the decoder at or above its
    // rate. The tap's integer decimator needs an exact divisor of the source
    // rate, so walk down from there to one that divides.
    std::int64_t factor = info.source_rate / spec.wideband_rate;
    while (factor > 1 && info.source_rate % factor != 0) {
        --factor;
    }
    const dsp::SampleRate rate = info.source_rate / factor;

    const std::scoped_lock held(sink_lock_);
    if (sink_closed_) {
        return fail("this server is stopping and will install no further sinks");
    }

    auto route = std::make_shared<DecodeRoute>(node->vrx, spec, engine::Demod::Raw);
    route->owner = this;
    route->lane = pick_event_lane();

    // The route's own LaneWork, as add_decoded's, so the decode, the fault
    // path and the queues are exactly the receiver path's.
    auto work = std::make_shared<const LaneWork>(
        [route, load = load_](const engine::AudioChunk& chunk) {
            const engine::LoadTimer timed(load->decode_ns);
            load->decode_chunks.fetch_add(1, std::memory_order_relaxed);
            const std::scoped_lock owned(route->lock);
            if (route->owner != nullptr) {
                route->owner->on_decoded_chunk(*route, chunk);
            }
        });

    // The tap's thread posts to the lane, which copies, so the chunk's span
    // need live no longer than this call. A wideband stream never retunes
    // under the route, so the epoch fence stays at zero.
    engine::WidebandTapConfig config;
    config.offset = offset;
    config.output_rate = rate;
    auto tap = engine_.attach_wideband_tap(
        config, [lane = route->lane, work, vrx = node->vrx,
                 eng = &engine_](const engine::WidebandChunk& chunk) -> Status {
            engine::AudioChunk audio;
            audio.vrx = vrx;
            audio.start = chunk.start;
            audio.rate = chunk.rate;
            audio.samples = chunk.iq;
            audio.channels = 2;
            static_cast<void>(lane->post(work, audio, runs_unthrottled(*eng)));
            return {};
        });
    if (!tap) {
        return std::unexpected(tap.error());
    }
    route->wideband_tap = *tap;
    route->nodes.push_back(std::move(node));
    decode_routes_.emplace(std::make_pair(route->vrx.value, std::string(spec.name)),
                           std::move(route));
    return rate;
}

void ServerImpl::end_decoded(const std::shared_ptr<DecodedNode>& node) {
    node->cancelled = true;

    auto found = decode_routes_.find(std::make_pair(node->vrx.value, node->decoder));
    if (found == decode_routes_.end()) {
        return;
    }

    bool last = false;
    {
        const std::scoped_lock held(found->second->lock);
        const auto before = found->second->nodes.size();
        std::erase(found->second->nodes, node);
        if (found->second->nodes.size() == before) {
            // Already ended: a cancel followed by the capability being dropped.
            return;
        }
        last = found->second->nodes.empty();
    }
    if (!last) {
        return;
    }

    auto route = found->second;
    decode_routes_.erase(found);

    // Unconditionally and without sink_lock_, for the reason end_rds_for_vrx
    // gives at length: a removal is always allowed, and skipping it when
    // stop() has set its flag is the window three sinks were once left in.
    if (route->wideband_tap != 0) {
        static_cast<void>(engine_.detach_wideband_tap(route->wideband_tap));
    } else if (route->fanout != nullptr) {
        // The shared sink comes off with the last decoder it carries.
        if (!route->fanout->remove(route.get())) {
            static_cast<void>(engine_.detach_audio_sink(route->vrx, route->fanout->sink));
            decode_fanouts_.erase(std::make_pair(route->vrx.value, route->lane.get()));
        }
        route->fanout = nullptr;
    }

    // Taken last, which waits for a dispatch already inside the decoder; the
    // callable keeps the route alive and finds owner null afterwards.
    const std::scoped_lock owned(route->lock);
    route->owner = nullptr;
}

void ServerImpl::send_decoded_ended(const std::shared_ptr<DecodedNode>& node,
                                    kj::StringPtr reason) {
    if (node->ended_sent) {
        return;
    }
    if (node->on_ended) {
        node->ended_sent = true;
        node->on_ended(std::string_view(reason.cStr(), reason.size()));
        return;
    }
    // Best effort, on send_audio_ended's terms.
    if (sends_ == nullptr) {
        return;
    }
    node->ended_sent = true;
    auto request = node->receiver.endedRequest();
    request.setReason(reason);
    sends_->add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
}

void ServerImpl::end_decode_route(const std::shared_ptr<DecodeRoute>& route,
                                  kj::StringPtr reason) {
    // The chunks already queued on the lane first, so the flush below closes
    // the stream the engine delivered rather than the part of it the lane
    // had reached.
    drain_lane(route->lane);

    std::vector<std::shared_ptr<DecodedNode>> nodes;
    {
        const std::scoped_lock held(route->lock);

        // The receiver has gone, so its stream has ended, and a decoder
        // holding a message open says what it recovered of it. D-STAR is the
        // one that holds one: a transmission comes over a superframe at a
        // time, and the frames since the last boundary would otherwise go
        // with the decoder. Not after a fault, which stopped the decoder on
        // a chunk it refused.
        if (route->decoder != nullptr && route->fault.empty()) {
            route->scratch.clear();
            route->decoder->flush(route->scratch);
            enqueue_decoded(*route);
            enqueue_images(*route);
        }
        nodes = route->nodes;
    }
    for (const auto& node : nodes) {
        // Never for a cancel the client asked for.
        if (!node->cancelled) {
            send_decoded_backlog(node);
            send_decoded_ended(node, reason);
        }
        end_decoded(node);
    }
}

void ServerImpl::send_decoded_backlog(const std::shared_ptr<DecodedNode>& node) {
    if (sends_ == nullptr) {
        return;
    }

    // Everything queued goes now, ahead of ended() on the same capability,
    // which Cap'n Proto delivers in the order it was sent. pump_decoded's
    // one-in-flight limit is the wire's pacing for a live stream and there is
    // no stream left to pace; left to it, what was still queued when the
    // receiver went would be dropped with the node, which is what happened to
    // it before 2026-09-23.
    std::deque<DecodedMessage> backlog;
    std::uint64_t dropped_before = 0;
    {
        const std::scoped_lock held(node->lock);
        backlog.swap(node->queue);
        dropped_before = node->dropped_before;
        node->dropped_before = 0;
        node->messages_sent += backlog.size();
    }
    for (DecodedMessage& message : backlog) {
        message.dropped_before = dropped_before;
        dropped_before = 0;
        auto request = node->receiver.messageRequest();
        write_decoded_message(request.initMessage(), message);
        sends_->add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
    }

    // Images likewise, so the close of an image the flush ended lands ahead
    // of ended().
    std::deque<DecodedImageEvent> images;
    std::uint64_t images_dropped = 0;
    {
        const std::scoped_lock held(node->lock);
        images.swap(node->image_queue);
        images_dropped = std::exchange(node->image_dropped_before, 0);
    }
    if (node->images_unsupported || node->forward) {
        return;
    }
    for (DecodedImageEvent& event : images) {
        event.dropped_before = std::exchange(images_dropped, 0);
        auto request = node->receiver.imageRequest();
        write_decoded_image(request.initEvent(), event);
        sends_->add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
    }
}

void ServerImpl::end_decoded_for_vrx(engine::VrxId vrx, kj::StringPtr reason) {
    std::vector<std::shared_ptr<DecodeRoute>> routes;
    for (const auto& [key, route] : decode_routes_) {
        if (key.first == vrx.value) {
            routes.push_back(route);
        }
    }
    for (const auto& route : routes) {
        end_decode_route(route, reason);
    }

    // After the routes end, so what a decoder flushed on its way out still
    // lands in the span it extends.
    close_decoded_annotations(vrx);
}

void ServerImpl::reset_decoded_for_vrx(engine::VrxId vrx, const engine::VrxStatus& status) {
    const std::uint64_t epoch_target = status.tuning_epoch;
    const auto [lower, upper] = decoded_passband(engine_.info(), status);

    // Before the routes take the new edges, so a span open at the old
    // frequency is written with the old one.
    close_decoded_annotations(vrx);
    for (const auto& [key, route] : decode_routes_) {
        if (key.first != vrx.value) {
            continue;
        }
        const std::scoped_lock held(route->lock);
        route->freq_lower_hz = lower;
        route->freq_upper_hz = upper;
        if (route->decoder != nullptr) {
            route->decoder->reset();

            // An image decoder closes what it held open as aborted on reset.
            // Queued now so the close goes ahead of the new tuning's rows.
            enqueue_images(*route);
        }

        // Never lowered, on reset_rds_for_vrx's argument: another session may
        // have retuned in between and read a higher number.
        route->epoch_target = std::max(route->epoch_target, epoch_target);

        // Messages already queued are left alone. Each was completed from the
        // old tuning and says so by its sample index, and a client that has
        // not read them yet is owed them: an event that happened is not made
        // false by the receiver moving afterwards.
    }
}

Expected<DecodedStats> ServerImpl::decoded_stats(DecodedNode& node) {
    auto found = decode_routes_.find(std::make_pair(node.vrx.value, node.decoder));
    if (found == decode_routes_.end()) {
        return fail("this decoded-message subscription's decoder is no longer attached");
    }

    // Everything the engine had delivered, decoded before it is counted: see
    // DecodeLane::drain. A client comparing messagesSent with what arrived
    // after the stream stopped needs the lane's queue in the count.
    drain_lane(found->second->lane);

    DecodedStats out;
    {
        const std::scoped_lock held(found->second->lock);
        out.chunks_discarded = found->second->chunks_discarded;
        out.sample_rate = found->second->rate;
    }
    {
        const std::scoped_lock held(node.lock);
        out.messages_sent = node.messages_sent;
        out.messages_dropped = node.messages_dropped;
        out.backlog = node.queue.size();
    }
    return out;
}

void ServerImpl::drain_decoded() {
    // Faults first. A decoder that refused a chunk has stopped for good, and
    // every subscriber to it is told why rather than left watching a stream
    // that went quiet.
    //
    // A ROUTE ITS LANE IS DECODING IS SKIPPED, NOT WAITED FOR. The lane holds
    // route.lock for the whole of a consume, and one consume can run for most
    // of a second: an MFSK or FSQ decoder's acquisition search is one block
    // of work. Waiting here held the whole loop for it, and every receiver's
    // audio with it, which was the chop an operator heard on picking Auto.
    // A skipped route is looked at again shortly, so what it queued before
    // this pass is not stranded until some other route rings.
    std::vector<std::pair<std::shared_ptr<DecodeRoute>, std::string>> faulted;
    std::vector<std::shared_ptr<DecodedNode>> ready;
    bool skipped = false;
    for (const auto& entry : decode_routes_) {
        const auto& route = entry.second;
        const std::unique_lock held(route->lock, std::try_to_lock);
        if (!held.owns_lock()) {
            skipped = true;
            continue;
        }
        if (!route->fault.empty() && !route->fault_reported) {
            route->fault_reported = true;
            faulted.emplace_back(route, route->fault);
            continue;
        }
        ready.insert(ready.end(), route->nodes.begin(), route->nodes.end());
    }

    for (const auto& [route, fault] : faulted) {
        const std::string reason = std::format("the {} decoder on receiver {} stopped: {}",
                                               route->spec.name, route->vrx.value, fault);
        end_decode_route(route, kj::StringPtr(reason.c_str()));
    }

    std::vector<std::shared_ptr<DecodedNode>> gone;
    for (const auto& node : ready) {
        if (node->cancelled) {
            gone.push_back(node);
            continue;
        }
        pump_decoded(node);
        pump_images(node);
    }
    for (const auto& node : gone) {
        end_decoded(node);
    }
    if (skipped) {
        retry_drain_decoded();
    }
}

void ServerImpl::retry_drain_decoded() {
    if (decoded_retry_pending_ || sends_ == nullptr || timer_ == nullptr) {
        return;
    }
    decoded_retry_pending_ = true;
    sends_->add(timer_->afterDelay(kDecodedRetryDelay).then([this]() {
        decoded_retry_pending_ = false;
        drain_decoded();
    }));
}

void ServerImpl::pump_images(const std::shared_ptr<DecodedNode>& node) {
    if (node->cancelled || node->image_in_flight || sends_ == nullptr || node->forward) {
        return;
    }

    DecodedImageEvent event;
    {
        const std::scoped_lock held(node->lock);
        if (node->images_unsupported) {
            node->image_queue.clear();
            return;
        }
        if (node->image_queue.empty()) {
            return;
        }
        event = std::move(node->image_queue.front());
        node->image_queue.pop_front();
        event.dropped_before = std::exchange(node->image_dropped_before, 0);
    }

    auto request = node->receiver.imageRequest();
    write_decoded_image(request.initEvent(), event);
    node->image_in_flight = true;

    auto weak = node->weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [this, weak]() {
            if (auto live = weak.lock()) {
                live->image_in_flight = false;
                pump_images(live);
            }
        },
        [this, weak](kj::Exception&& failure) {
            auto live = weak.lock();
            if (live == nullptr) {
                return;
            }
            live->image_in_flight = false;

            // A client older than DecodedReceiver.image: images stop, the
            // subscription and its messages do not.
            if (failure.getType() == kj::Exception::Type::UNIMPLEMENTED) {
                live->images_unsupported = true;
                const std::scoped_lock held(live->lock);
                live->image_queue.clear();
                return;
            }

            // Anything else is pump_decoded's failure, handled the same way.
            live->cancelled = true;
            if (failure.getType() == kj::Exception::Type::DISCONNECTED) {
                return;
            }
            send_decoded_ended(live, kj::str("this receiver failed the image call, so the "
                                             "engine stopped sending to it: ",
                                             failure.getDescription()));
        }));
}

void ServerImpl::pump_decoded(const std::shared_ptr<DecodedNode>& node) {
    // One message in flight per subscription, the wire's own serialisation;
    // anything arriving meanwhile is queued, as audio's chunks are.
    if (node->cancelled || node->in_flight || sends_ == nullptr) {
        return;
    }

    DecodedMessage message;
    std::uint64_t dropped_before = 0;
    {
        const std::scoped_lock held(node->lock);
        if (node->queue.empty()) {
            return;
        }
        message = std::move(node->queue.front());
        node->queue.pop_front();
        dropped_before = node->dropped_before;
        node->dropped_before = 0;
        ++node->messages_sent;
    }
    message.dropped_before = dropped_before;

    auto request = node->receiver.messageRequest();
    write_decoded_message(request.initMessage(), message);
    node->in_flight = true;

    auto weak = node->weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [this, weak]() {
            if (auto live = weak.lock()) {
                live->in_flight = false;
                pump_decoded(live);
            }
        },
        [this, weak](kj::Exception&& failure) {
            // pump_audio's two cases: a connection that went has nothing left
            // to tell, and a receiver that threw is still there to be told.
            auto live = weak.lock();
            if (live == nullptr) {
                return;
            }
            live->in_flight = false;
            live->cancelled = true;
            if (failure.getType() == kj::Exception::Type::DISCONNECTED) {
                return;
            }
            send_decoded_ended(live, kj::str("this receiver failed the message call, so the "
                                             "subscription was ended: ",
                                             failure.getDescription()));
        }));
}

void ServerImpl::add_subscription(std::shared_ptr<Subscription> subscription) {
    subscriptions_.push_back(std::move(subscription));
    refresh_subscriber_summary();
}

void ServerImpl::end_subscription(const std::shared_ptr<Subscription>& subscription) {
    subscription->cancelled = true;
    std::erase(subscriptions_, subscription);
    refresh_subscriber_summary();
}

// ---------------------------------------------------------------------------
// Signal decoder plugins
// ---------------------------------------------------------------------------

namespace {

// Why a decoder cannot run on a receiver at `center`, or empty when it can.
[[nodiscard]] std::string signal_decoder_out_of_span(const decode::SignalDecoderInfo& info,
                                                     dsp::Hertz center,
                                                     dsp::SampleRate source_rate) {
    const double edge = std::abs(static_cast<double>(center)) + info.bandwidth_hz / 2.0;
    if (edge <= static_cast<double>(source_rate) / 2.0) {
        return {};
    }
    return std::format("{} needs {:.0f} kHz around the receiver, and part of that is outside what "
                       "the radio is receiving; tune the radio closer to the station",
                       info.name, info.bandwidth_hz / 1000.0);
}

}  // namespace

Expected<SignalDecoderStatus> ServerImpl::set_signal_decoder(engine::VrxId vrx, bool on,
                                                             const std::string& plugin) {
    const auto status = engine_.vrx_status(vrx);
    if (!status) {
        return std::unexpected(status.error());
    }
    if (!on) {
        end_signal_decoder(vrx);
        return SignalDecoderStatus{};
    }

    const std::string_view mode = engine::demod_name(status->params.demod);
    const decode::SignalDecoderInfo* const info =
        signal_set_ == nullptr || !engine::produces_audio(status->params.demod)
            ? nullptr
            : signal_set_->find(plugin, mode);
    if (info == nullptr) {
        return fail(plugin.empty()
                        ? std::format("no signal decoder plugin is loaded that serves {}", mode)
                        : std::format("no loaded signal decoder plugin called {} serves {}", plugin,
                                      mode));
    }
    if (engine_.is_timeshift_vrx(vrx)) {
        return fail(std::format("{} reads the radio as it arrives, and this receiver plays what "
                                "was held earlier",
                                info->name));
    }
    if (const auto slot = signal_slots_.find(vrx.value); slot != signal_slots_.end()) {
        if (SignalDecoderStatus now = slot->second.run->status();
            now.on && now.plugin == info->name) {
            return now;
        }
    }

    const engine::EngineInfo source = engine_.info();
    auto rate = decode::choose_signal_decoder_rate(*info, source.source_rate);
    if (!rate) {
        return std::unexpected(rate.error());
    }
    const dsp::Hertz center = status->params.center;
    if (std::string why = signal_decoder_out_of_span(*info, center, source.source_rate);
        !why.empty()) {
        return fail(std::move(why));
    }

    const std::scoped_lock held(sink_lock_);
    if (sink_closed_) {
        return fail("this server is stopping and will install no further sinks");
    }
    end_signal_decoder(vrx);

    SignalDecoderRun::Config config;
    config.set = signal_set_;
    config.info = *info;
    config.rate = *rate;
    config.center_hz = source.source_center == 0 ? 0 : source.source_center + center;
    config.audio_rate = static_cast<std::uint32_t>(status->effective_audio_rate());
    auto run = std::make_shared<SignalDecoderRun>(std::move(config));

    engine::WidebandTapConfig tap_config;
    tap_config.offset = center;
    tap_config.decimation = rate->decimation;
    auto tap = engine_.attach_wideband_tap(
        tap_config, [run](const engine::WidebandChunk& chunk) -> Status {
            run->feed(chunk);
            return {};
        });
    if (!tap) {
        run->request_stop();
        signal_retiring_.push_back({vrx.value, std::move(run)});
        return std::unexpected(tap.error());
    }
    signal_slots_[vrx.value] = {run, *tap};

    if (const auto route = audio_routes_.find(vrx.value); route != audio_routes_.end()) {
        const std::scoped_lock owned(route->second->lock);
        // One that is still fading out keeps its place until it is done;
        // reap_signal_decoders hands over.
        if (!route->second->carries_voice() && route->second->signal == nullptr) {
            route->second->signal = run;
        }
    }
    return run->status();
}

Status ServerImpl::select_signal_program(engine::VrxId vrx, std::uint32_t program) {
    const auto slot = signal_slots_.find(vrx.value);
    if (slot == signal_slots_.end() || !slot->second.run->status().on) {
        return fail(std::format("receiver {} has no signal decoder on", vrx.value));
    }
    if (!slot->second.run->select(program)) {
        return fail(std::format("{} has no program {} on this station",
                                slot->second.run->info().name, program));
    }
    return {};
}

Expected<SignalDecoderStatus> ServerImpl::signal_decoder_status(engine::VrxId vrx) {
    if (const auto slot = signal_slots_.find(vrx.value); slot != signal_slots_.end()) {
        return slot->second.run->status();
    }
    if (const auto known = engine_.vrx_status(vrx); !known) {
        return std::unexpected(known.error());
    }
    return SignalDecoderStatus{};
}

void ServerImpl::follow_signal_decoder(engine::VrxId vrx) {
    const auto slot = signal_slots_.find(vrx.value);
    if (slot == signal_slots_.end() || slot->second.tap == 0) {
        return;
    }
    const auto status = engine_.vrx_status(vrx);
    if (!status) {
        return;
    }
    SignalDecoderRun& run = *slot->second.run;
    const dsp::Hertz center = status->params.center;
    std::string why = signal_decoder_out_of_span(run.info(), center, engine_.info().source_rate);
    if (why.empty()) {
        // Nothing moves, and the decoder hears of nothing, when the retune was
        // of the filter alone.
        static_cast<void>(engine_.retune_wideband_tap(slot->second.tap, center));
    }
    run.set_blocked(std::move(why));
}

void ServerImpl::end_signal_decoder(engine::VrxId vrx) {
    const auto slot = signal_slots_.find(vrx.value);
    if (slot == signal_slots_.end()) {
        return;
    }
    if (slot->second.tap != 0) {
        // Refused only when the source closed and took the tap with it.
        static_cast<void>(engine_.detach_wideband_tap(slot->second.tap));
    }
    slot->second.run->request_stop();
    signal_retiring_.push_back({vrx.value, std::move(slot->second.run)});
    signal_slots_.erase(slot);
}

void ServerImpl::reap_signal_decoders() {
    for (auto& [vrx, slot] : signal_slots_) {
        if (slot.tap != 0 && slot.run->finished()) {
            static_cast<void>(engine_.detach_wideband_tap(slot.tap));
            slot.tap = 0;
        }
    }
    std::erase_if(signal_retiring_, [this](const RetiringSignal& entry) {
        if (const auto route = audio_routes_.find(entry.vrx); route != audio_routes_.end()) {
            const std::scoped_lock owned(route->second->lock);
            if (route->second->signal == entry.run) {
                if (entry.run->audible()) {
                    return false;
                }
                const auto next = signal_slots_.find(entry.vrx);
                route->second->signal =
                    next == signal_slots_.end() ? nullptr : next->second.run;
            }
        }
        return entry.run->finished();
    });
}

void ServerImpl::release_source_state(kj::StringPtr reason) {
    while (!signal_slots_.empty()) {
        end_signal_decoder(engine::VrxId{signal_slots_.begin()->first});
    }

    // Audio first, because it is the only one of the four that tells the
    // client. A subscriber holding an AudioSubscription hears the stream end
    // with this reason in it; a spectrum or passband subscriber finds out by
    // the frames stopping, which is the shape those two already have and is
    // why neither grew an ended() call for this.
    //
    // A copy of the keys, because end_audio_for_vrx erases from audio_routes_
    // through end_audio and walking the map while it does is a dangling
    // iterator. The same for the two maps below it.
    std::vector<std::uint32_t> audio_ids;
    audio_ids.reserve(audio_routes_.size());
    for (const auto& entry : audio_routes_) {
        audio_ids.push_back(entry.first);
    }
    for (const std::uint32_t id : audio_ids) {
        end_audio_for_vrx(engine::VrxId{id}, reason);
    }

    std::vector<std::uint32_t> rds_ids;
    rds_ids.reserve(rds_routes_.size());
    for (const auto& entry : rds_routes_) {
        rds_ids.push_back(entry.first);
    }
    for (const std::uint32_t id : rds_ids) {
        end_rds_for_vrx(engine::VrxId{id});
    }

    // Every event decoder, telling its subscribers why, as audio's are told.
    std::vector<std::shared_ptr<DecodeRoute>> decode_routes;
    decode_routes.reserve(decode_routes_.size());
    for (const auto& entry : decode_routes_) {
        decode_routes.push_back(entry.second);
    }
    for (const auto& route : decode_routes) {
        end_decode_route(route, reason);
    }

    // Every receiver a client was told about goes with the source, and the
    // engine reports none of them one by one, so each subscriber is told here,
    // receiver by receiver, while the ownership record can still say whose
    // each was. Without this a client that never polls would go on showing
    // every receiver the closed source had.
    //
    // Gathered first because announcing edits each node's known set.
    std::set<std::uint32_t> announced;
    for (const auto& node : vrx_event_nodes_) {
        announced.insert(node->known.begin(), node->known.end());
    }
    for (const std::uint32_t id : announced) {
        announce_vrx_removed(engine::VrxId{id},
                             "the engine's source was closed, and every receiver went with it");
    }

    // Every receiver goes with the source, so nothing is left to own. A
    // session ending later would otherwise try to remove ids that belonged to
    // the old stream, which the engine refuses harmlessly and which would
    // still be work done against a graph that no longer exists.
    vrx_owners_.clear();

    // Every passband node, through end_passband so the per-receiver refcount
    // and the engine detach both happen exactly as they do for a cancel. A
    // copy again: end_passband erases from passband_nodes_.
    const std::vector<std::shared_ptr<PassbandNode>> nodes = passband_nodes_;
    for (const auto& node : nodes) {
        end_passband(node);
    }

    // Belt and braces after that walk. end_passband only detaches when the
    // count it decrements reaches zero, and a receiver whose nodes were all
    // already cancelled leaves a count behind with no node to drive it to
    // zero. Nothing should be left here; anything that is would be a sink on
    // a graph about to be destroyed.
    for (const auto& entry : passband_sinks_) {
        detach_passband_sink(engine::VrxId{entry.first});
    }
    passband_sinks_.clear();

    const std::vector<std::shared_ptr<Subscription>> spectrum = subscriptions_;
    for (const auto& subscription : spectrum) {
        end_subscription(subscription);
    }
    subscriptions_.clear();
    refresh_subscriber_summary();

    {
        std::scoped_lock held(sink_lock_);
        if (sink_installed_) {
            static_cast<void>(engine_.set_spectrum_sink({}));
            sink_installed_ = false;
        }
    }

    // The detector, and the front end monitor that reads its arrays. Under
    // detect_lock_ alone rather than after a join, unlike stop(): the two
    // threads that can be inside the detector are this one and the sigid
    // lane, this one is here, and the lane takes this lock to feed it. The
    // generation bumped inside withdraw_detections_locked is what stops a
    // frame of this stream the lane still holds from reaching the detector
    // built for the next one.
    //
    // WHAT THE END OF THE FIRST SENTENCE USED TO SAY: "this one and the engine's
    // completion thread, this one is here, and the completion thread takes
    // this lock to feed it".
    //
    // detector_fault_ is cleared as well. A fault is a statement about the
    // stream that produced it, so carrying one across a close would refuse
    // every detections call on the next source for a reason that happened to
    // a different radio.
    {
        std::scoped_lock held(detect_lock_);
        detecting_.store(false, std::memory_order_relaxed);
        detector_.reset();
        annotator_.reset();
        tier_two_.reset();
        tier_two_decision_ = 0;
        detector_fault_.clear();
        front_end_.reset();
        have_front_end_decision_ = false;
        last_front_end_decision_ = 0;
        withdraw_detections_locked();
    }

    // The decoded spans belong to the stream too, and the next one counts
    // its indices from its own start.
    finish_decoded_annotations();

    // The queued copies, which are the old stream's frames numbered in its
    // sample indices. The spare pools are left: they are memory this server
    // reuses and carry no stream in them.
    {
        std::scoped_lock held(frame_lock_);
        if (pending_ != nullptr) {
            spare_.push_back(std::move(pending_));
            pending_.reset();
        }
        passband_pending_.clear();
    }
}

Status ServerImpl::open_source(std::string_view uri) {
    if (auto opened = engine_.open_source(uri); !opened) {
        return opened;
    }

    // Put back at once rather than left to the next subscribeSpectrum, for
    // the reason Server::create installs it in the first place: a recorder
    // with no subscribers still wants the detector and the front-end monitor
    // to have frames, and both are fed from this sink.
    //
    // DISCARDED, ON EXACTLY create's REASONING AND NOT OUT OF HASTE. The
    // source is open. Returning this refusal would answer a call that
    // succeeded with a failure, and a client reading that would undo an open
    // that worked or, worse, open again and be told it already has one. An
    // engine built with spectrum_transform at zero refuses here for the life
    // of the server and serves everything else perfectly well; subscribeSpectrum
    // makes the same call and reports the engine's own sentence to whoever
    // asks for a spectrum.
    static_cast<void>(ensure_sink());

    source_retunes_ = 0;
    plugin::Event event;
    event.type = RV_ENGINE_EVENT_SOURCE_OPENED;
    event.center_hz = static_cast<std::int64_t>(engine_.info().source_center);
    emit_plugin_event(event);
    return {};
}

Status ServerImpl::close_source() {
    flush_capture_annotations();
    release_source_state("the engine's source was closed, so this stream has ended");
    if (auto closed = engine_.close_source(); !closed) {
        return closed;
    }
    plugin::Event event;
    event.type = RV_ENGINE_EVENT_SOURCE_CLOSED;
    emit_plugin_event(event);
    return {};
}

// BOTH OF THOSE BLOCK THE EVENT LOOP, AND THAT IS A CHOICE RATHER THAN AN
// OVERSIGHT.
//
// The note at the top of this file says listSources is the only engine-facing
// call that opens hardware and that the loop must stay free while it runs. That
// rule is about listSources specifically and the reason is in its own shape: it
// opens EVERY device, including indices with nothing behind them, so it pays a
// libusb timeout per absent dongle and can take seconds on a machine with none.
//
// These two open or close ONE named device, which is what setSourceCenter
// already does on this loop: rtlsdr_set_center_freq is a USB control transfer
// and nobody moved it off. rtlsdr_open plus a claim and a reset, and on the way
// out rtlsdr_cancel_async plus the worker joining and the scheduler retiring
// what is already submitted, are tens to low hundreds of milliseconds on the
// hardware this has run on. On the loop that is a hitch in the other polls, not
// a freeze, and Engine::close_source's five second ceiling bounds the worst
// case rather than leaving it open.
//
// What would change this: a backend whose open is slow enough to matter, or a
// second client whose polls must not hitch while the first changes radios.
// list_sources is the worked pattern for moving it, and it costs a worker
// thread, a queue and a cross-thread fulfiller.

void ServerImpl::drop_cancelled() {
    std::erase_if(subscriptions_, [](const std::shared_ptr<Subscription>& subscription) {
        return subscription->cancelled;
    });
    refresh_subscriber_summary();
}

void ServerImpl::refresh_subscriber_summary() {
    std::uint32_t count = 0;
    std::uint32_t stride = 0;
    for (const auto& subscription : subscriptions_) {
        if (subscription->cancelled) {
            continue;
        }
        ++count;
        stride = stride == 0 ? subscription->every_nth
                             : std::gcd(stride, subscription->every_nth);
    }

    subscribers_.store(count, std::memory_order_relaxed);
    stride_.store(stride == 0 ? 1U : stride, std::memory_order_relaxed);
}

kj::Promise<SourceListing> ServerImpl::list_sources() {
    // Created on the loop thread on purpose: kj ties the promise to the
    // calling thread's event loop and only the fulfiller may cross. The
    // continuation in SessionImpl::listSources therefore runs here, which is
    // the only thread allowed to write the call's results.
    auto listing = kj::newPromiseAndCrossThreadFulfiller<SourceListing>();

    {
        std::scoped_lock held(listing_lock_);
        if (listings_closed_) {
            return to_exception(Error{"this RPC server is stopping and will not open a device "
                                      "to enumerate sources"});
        }

        if (!listings_thread_.joinable()) {
            try {
                listings_thread_ = std::thread([this] { run_listings(); });
            } catch (const std::exception& error) {
                return to_exception(
                    Error{std::format("the RPC server could not start the thread that "
                                      "enumerates sources: {}",
                                      error.what())});
            }
        }

        listings_.push_back(kj::mv(listing.fulfiller));
    }

    listing_wake_.notify_one();
    return kj::mv(listing.promise);
}

void ServerImpl::run_listings() {
    describe_this_thread(L"revenant rpc listings", ThreadClass::Display);
    for (;;) {
        ListingFulfiller job;
        {
            std::unique_lock held(listing_lock_);
            listing_wake_.wait(held,
                               [this] { return listings_closed_ || !listings_.empty(); });
            if (listings_closed_) {
                break;
            }
            job = kj::mv(listings_.front());
            listings_.pop_front();
        }

        // The device open, off the loop thread, one at a time. Serialised
        // because two concurrent opens of one dongle would have each report
        // the other's process as holding it.
        auto described = source::describe_sources();
        if (described) {
            job->fulfill(std::move(*described));
        } else {
            job->reject(to_exception(described.error()));
        }
    }

    // Whatever was still queued when stop() came through. Rejected rather
    // than dropped: dropping the fulfiller resolves the promise too, but with
    // kj's own "fulfiller destroyed" text, which tells the client nothing
    // about what happened to the server.
    std::deque<ListingFulfiller> abandoned;
    {
        std::scoped_lock held(listing_lock_);
        abandoned.swap(listings_);
    }
    for (auto& job : abandoned) {
        job->reject(to_exception(Error{"the RPC server stopped before this listing ran"}));
    }
}

void ServerImpl::close_listings() {
    {
        std::scoped_lock held(listing_lock_);
        listings_closed_ = true;
    }
    listing_wake_.notify_all();

    if (listings_thread_.joinable()) {
        // Bounded by one source::describe_sources() already in progress,
        // which is a device open. That cost has not gone anywhere; it is now
        // paid by whoever stops the server rather than by every client on the
        // socket.
        listings_thread_.join();
    }
}

// ---------------------------------------------------------------------------
// The rolling capture, browsed
// ---------------------------------------------------------------------------

namespace {

// Every hit a search sends at most, whatever the query asks: ten thousand
// rows is about a megabyte on the wire and more than a list in a window can
// usefully show. CaptureSearchResult::matched says how many there were.
constexpr std::uint32_t kMaxCaptureHits = 10'000;

// A request for more buckets than this is refused rather than computed. A
// day in one-second buckets is 86400, and a client asking for a year of them
// has made an arithmetic mistake rather than a request.
constexpr std::int64_t kMaxOccupancyBuckets = 200'000;

[[nodiscard]] Error capture_off() {
    return Error{"this engine keeps no rolling capture: it was started without --capture, "
                 "so there is nothing to browse"};
}

// How much of the air around a hit its replay carries. The hit alone is often
// under a second, one row of waterfall that ended before anything could be
// heard, and a replay that starts on the hit's first sample starts the
// detector's one second integration and a decoder's lock there too, so the
// start of the transmission was never heard either. The capture source clamps
// both ends to what is on disk.
constexpr std::int64_t kReplayLeadNs = 3'000'000'000;
constexpr std::int64_t kReplayTailNs = 2'000'000'000;

// A replay of [from_ns, to_ns) over the engine's own root, at realtime. Whole
// nanoseconds rather than ISO text, because the ISO form a capture URI takes
// is to the millisecond and a hit is not.
[[nodiscard]] std::string replay_uri(std::string_view root, std::int64_t from_ns,
                                     std::int64_t to_ns) {
    std::string encoded;
    for (const char c : root) {
        const auto byte = static_cast<unsigned char>(c);
        const bool plain = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                           (byte >= '0' && byte <= '9') || c == '-' || c == '.' || c == '_' ||
                           c == '~' || c == '/' || c == ':';
        encoded += plain ? std::string(1, c) : std::format("%{:02X}", byte);
    }
    // A share is //server/share, which the registry reads as the authority. A
    // drive path needs the third slash so C: is not taken for a host.
    std::string uri = "capture:";
    if (encoded.starts_with("//")) {
        uri += encoded;
    } else if (encoded.starts_with('/')) {
        uri += "//" + encoded;
    } else {
        uri += "///" + encoded;
    }
    return std::format("{}?from={}&to={}&pace=1", uri, from_ns, to_ns);
}

}  // namespace

template <typename T>
kj::Promise<T> ServerImpl::on_capture_worker(std::function<Expected<T>()> work) {
    if (capture_root_.empty()) {
        return to_exception(capture_off());
    }

    // Made on the loop thread, as list_sources makes its promise: only the
    // fulfiller crosses.
    auto answer = kj::newPromiseAndCrossThreadFulfiller<T>();
    auto fulfiller =
        std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<T>>>(kj::mv(answer.fulfiller));
    CaptureJob job = [fulfiller, work = std::move(work)](bool run) {
        if (!run) {
            (*fulfiller)->reject(
                to_exception(Error{"the RPC server stopped before this capture call ran"}));
            return;
        }
        auto result = work();
        if (result) {
            (*fulfiller)->fulfill(std::move(*result));
        } else {
            (*fulfiller)->reject(to_exception(result.error()));
        }
    };

    {
        const std::scoped_lock held(capture_jobs_lock_);
        if (capture_jobs_closed_) {
            return to_exception(Error{"this RPC server is stopping and will not read the capture"});
        }
        if (!capture_thread_.joinable()) {
            try {
                capture_thread_ = std::thread([this] { run_capture_jobs(); });
            } catch (const std::exception& error) {
                return to_exception(Error{std::format(
                    "the RPC server could not start the thread that reads the capture: {}",
                    error.what())});
            }
        }
        capture_jobs_.push_back(std::move(job));
    }
    capture_wake_.notify_one();
    return kj::mv(answer.promise);
}

void ServerImpl::run_capture_jobs() {
    describe_this_thread(L"revenant rpc capture", ThreadClass::Display);
    for (;;) {
        CaptureJob job;
        {
            std::unique_lock held(capture_jobs_lock_);
            capture_wake_.wait(held,
                               [this] { return capture_jobs_closed_ || !capture_jobs_.empty(); });
            if (capture_jobs_closed_) {
                break;
            }
            job = std::move(capture_jobs_.front());
            capture_jobs_.pop_front();
        }
        job(true);
    }

    std::deque<CaptureJob> abandoned;
    {
        const std::scoped_lock held(capture_jobs_lock_);
        abandoned.swap(capture_jobs_);
    }
    for (CaptureJob& job : abandoned) {
        job(false);
    }
}

void ServerImpl::close_capture_jobs() {
    {
        const std::scoped_lock held(capture_jobs_lock_);
        capture_jobs_closed_ = true;
    }
    capture_wake_.notify_all();
    if (capture_thread_.joinable()) {
        // Bounded by the one job already running, a catalog refresh or a
        // search's reads.
        capture_thread_.join();
    }
}

Expected<const capture::Catalog*> ServerImpl::fresh_catalog() {
    if (catalog_.has_value()) {
        if (auto refreshed = catalog_->refresh(); !refreshed) {
            return std::unexpected(with_context(refreshed.error(), "the rolling capture"));
        }
        return &*catalog_;
    }

    // The writer makes the root when its first stream starts, so an engine
    // that has not run yet has none, and that is an empty capture rather than
    // a broken one.
    std::error_code ec;
    const std::filesystem::path root(std::u8string(capture_root_.begin(), capture_root_.end()));
    if (!std::filesystem::exists(root, ec)) {
        return nullptr;
    }
    auto opened = capture::Catalog::open(capture_root_);
    if (!opened) {
        return std::unexpected(with_context(opened.error(), "the rolling capture"));
    }
    catalog_.emplace(std::move(*opened));
    return &*catalog_;
}

std::vector<capture::IndexedSegment> ServerImpl::indexed_segments(
    std::span<const capture::CatalogSegment> segments, std::vector<std::string>& skipped) {
    // The catalog's annotations do not say which generator wrote them or
    // which track, and a query filters on the one and a hit reports the
    // other, so the meta is read again: once per size it has had.
    std::vector<capture::IndexedSegment> out;
    out.reserve(segments.size());
    for (const capture::CatalogSegment& segment : segments) {
        auto cached = annotation_cache_.find(segment.meta_path);
        if (cached == annotation_cache_.end() || cached->second.meta_bytes != segment.meta_bytes) {
            auto annotations = capture::read_annotations(segment.meta_path);
            if (!annotations) {
                skipped.push_back(
                    std::format("{}: {}", segment.meta_path, annotations.error().message));
                continue;
            }
            auto stamps = capture::read_index_stamps(segment.meta_path);
            if (!stamps) {
                skipped.push_back(std::format("{}: {}", segment.meta_path, stamps.error().message));
                continue;
            }
            cached = annotation_cache_
                         .insert_or_assign(segment.meta_path,
                                           CachedMeta{segment.meta_bytes, std::move(*annotations),
                                                      std::move(*stamps)})
                         .first;
        }
        out.push_back(capture::IndexedSegment{segment.data_path, segment.info,
                                              cached->second.annotations,
                                              cached->second.stamps});
    }

    // The ring deletes segments, and their entries would otherwise stay for
    // the life of the server. Swept only once the cache has outgrown the
    // catalog, so a steady state costs nothing.
    if (catalog_.has_value() && annotation_cache_.size() > 2 * catalog_->segments().size() + 64) {
        std::set<std::string_view> live;
        for (const capture::CatalogSegment& segment : catalog_->segments()) {
            live.insert(segment.meta_path);
        }
        std::erase_if(annotation_cache_,
                      [&](const auto& entry) { return !live.contains(entry.first); });
    }
    return out;
}

kj::Promise<CaptureCatalog> ServerImpl::capture_catalog(std::int64_t from_ns, std::int64_t to_ns) {
    if (to_ns <= from_ns) {
        return to_exception(Error{std::format(
            "captureCatalog was asked for {} to {}, which is empty or backwards", from_ns, to_ns)});
    }
    return on_capture_worker<CaptureCatalog>([this, from_ns, to_ns]() -> Expected<CaptureCatalog> {
        auto fresh = fresh_catalog();
        if (!fresh) {
            return std::unexpected(fresh.error());
        }
        CaptureCatalog out;
        const capture::Catalog* const catalog = *fresh;
        if (catalog == nullptr) {
            return out;
        }

        const std::vector<capture::CatalogSegment> segments = catalog->overlapping(from_ns, to_ns);
        out.segments.reserve(segments.size());
        std::map<std::uint64_t, std::vector<const capture::CatalogSegment*>> by_epoch;
        for (const capture::CatalogSegment& segment : segments) {
            CaptureSegment row;
            row.start_ns = segment.info.start_ns();
            row.duration_ns = segment.end_ns() - row.start_ns;
            row.center_hz = segment.info.center;
            row.sample_rate = segment.info.rate;
            row.format = source::format_name(segment.info.format);
            row.bytes = segment.data_bytes + segment.meta_bytes;
            row.close_reason = segment.close_reason;
            row.annotations = static_cast<std::uint32_t>(segment.annotations.size());
            row.stream_epoch = segment.info.stream_epoch;
            row.first_index = segment.info.first_index;
            row.sample_count = segment.info.sample_count;
            out.captured_ns += row.duration_ns;
            out.bytes += row.bytes;
            out.segments.push_back(std::move(row));
            by_epoch[segment.info.stream_epoch].push_back(&segment);
        }

        // Per epoch, because indices compare only within one: a new epoch is
        // a restarted source, not lost samples. revenant-capture list's rule.
        for (auto& [epoch, run] : by_epoch) {
            std::ranges::sort(run, {},
                              [](const capture::CatalogSegment* s) { return s->info.first_index; });
            for (std::size_t i = 1; i < run.size(); ++i) {
                const capture::CatalogSegment& before = *run[i - 1];
                const capture::CatalogSegment& after = *run[i];
                if (after.info.first_index <= before.info.end_index()) {
                    continue;
                }
                out.gaps.push_back(CaptureGap{epoch, before.end_ns(), after.info.start_ns(),
                                              after.info.first_index - before.info.end_index()});
            }
        }
        std::ranges::sort(out.gaps, {}, &CaptureGap::from_ns);

        out.root_bytes = catalog->total_bytes();
        for (const capture::UnfinishedSegment& file : catalog->unfinished()) {
            ++(file.in_progress ? out.in_progress : out.orphaned);
        }
        for (const capture::CatalogProblem& problem : catalog->problems()) {
            out.problems.push_back(std::format("{}: {}", problem.path, problem.reason));
        }
        return out;
    });
}

kj::Promise<CaptureSearchResult> ServerImpl::capture_search(capture::Query query,
                                                            std::uint32_t limit) {
    const std::uint32_t cap = limit == 0 ? kMaxCaptureHits : std::min(limit, kMaxCaptureHits);
    return on_capture_worker<CaptureSearchResult>(
        [this, query = std::move(query), cap]() -> Expected<CaptureSearchResult> {
            auto fresh = fresh_catalog();
            if (!fresh) {
                return std::unexpected(fresh.error());
            }
            CaptureSearchResult out;
            const capture::Catalog* const catalog = *fresh;
            if (catalog == nullptr) {
                return out;
            }

            // Only the segments the time filter can reach are read.
            const std::vector<capture::CatalogSegment> segments = catalog->overlapping(
                query.from_ns.value_or(std::numeric_limits<std::int64_t>::min()),
                query.to_ns.value_or(std::numeric_limits<std::int64_t>::max()));
            const std::vector<capture::IndexedSegment> indexed =
                indexed_segments(segments, out.skipped);
            const std::vector<capture::Hit> hits = capture::run_query(indexed, query);

            out.matched = hits.size();
            const std::size_t sent = std::min<std::size_t>(hits.size(), cap);
            out.hits.reserve(sent);
            for (std::size_t i = 0; i < sent; ++i) {
                const capture::Hit& hit = hits[i];
                CaptureHit row;
                row.start_ns = hit.start_ns;
                row.end_ns = hit.end_ns;
                row.freq_lower_hz = hit.freq_lower;
                row.freq_upper_hz = hit.freq_upper;
                row.confidence = hit.confidence;
                row.snr_db = hit.snr_db;
                row.peak_db = hit.peak_db;
                row.family = hit.family;
                row.generator = hit.generator;
                row.track_id = hit.track_id;
                row.decoder = hit.decoder;
                row.decoded = hit.decoded;
                row.replay_uri = replay_uri(capture_root_, hit.start_ns - kReplayLeadNs,
                                            hit.end_ns + kReplayTailNs);
                out.hits.push_back(std::move(row));
            }
            return out;
        });
}

kj::Promise<std::vector<CaptureBucket>> ServerImpl::capture_occupancy(
    capture::OccupancyRequest request) {
    // Refused here, before the worker, for a bucket count the answer could
    // not carry. search.h's occupancy refuses the rest in its own words.
    if (request.bucket_ns > 0 && request.to_ns > request.from_ns &&
        (request.to_ns - request.from_ns) / request.bucket_ns >= kMaxOccupancyBuckets) {
        return to_exception(Error{std::format(
            "captureOccupancy was asked for {} buckets of {} ns, and the most it answers is {}",
            (request.to_ns - request.from_ns) / request.bucket_ns, request.bucket_ns,
            kMaxOccupancyBuckets)});
    }
    return on_capture_worker<std::vector<CaptureBucket>>(
        [this, request = std::move(request)]() -> Expected<std::vector<CaptureBucket>> {
            auto fresh = fresh_catalog();
            if (!fresh) {
                return std::unexpected(fresh.error());
            }
            std::vector<capture::IndexedSegment> indexed;
            if (const capture::Catalog* const catalog = *fresh; catalog != nullptr) {
                // A segment whose meta will not read is left out, so its time
                // counts as not captured rather than as quiet.
                std::vector<std::string> skipped;
                const std::vector<capture::CatalogSegment> segments =
                    catalog->overlapping(request.from_ns, request.to_ns);
                indexed = indexed_segments(segments, skipped);
            }
            auto buckets = capture::occupancy(indexed, request);
            if (!buckets) {
                return std::unexpected(buckets.error());
            }
            std::vector<CaptureBucket> out;
            out.reserve(buckets->size());
            for (const capture::OccupancyBucket& bucket : *buckets) {
                out.push_back(CaptureBucket{bucket.start_ns, bucket.end_ns, bucket.occupied,
                                            bucket.captured, bucket.hits});
            }
            return out;
        });
}

// ---------------------------------------------------------------------------
// Speech to text
// ---------------------------------------------------------------------------

namespace {

// How a receiver's utterances are cut, or nothing when it is not transcribed.
// The owner's rule of 2026-10-03: every mode that makes speech, wfm only when
// chosen in, and the modes with no speech never.
[[nodiscard]] std::optional<transcribe::SegmentBy> segment_for(const engine::VrxParams& params,
                                                                TranscribeChoice choice) {
    if (choice == TranscribeChoice::Off) {
        return std::nullopt;
    }

    // An analogue receiver whose squelch is set closes between transmissions,
    // which is the cleanest cut there is. One left at the default never
    // closes, and its utterances are found by level. -200 is VrxParams'
    // default, "open"; anything the operator set is well above -199.
    const transcribe::SegmentBy analogue = params.squelch_dbfs > -199.0
                                               ? transcribe::SegmentBy::Squelch
                                               : transcribe::SegmentBy::Level;
    switch (params.demod) {
        case engine::Demod::P25p1:
        case engine::Demod::Dstar:
        case engine::Demod::Dmr: return transcribe::SegmentBy::Call;
        case engine::Demod::Am:
        case engine::Demod::Sam:
        case engine::Demod::Nfm:
        case engine::Demod::Usb:
        case engine::Demod::Lsb:
        case engine::Demod::Dsb: return analogue;
        case engine::Demod::Wfm:
            if (choice == TranscribeChoice::On) {
                return analogue;
            }
            return std::nullopt;
        case engine::Demod::Raw:
        case engine::Demod::Tetra:
        case engine::Demod::Cw: return std::nullopt;
    }
    return std::nullopt;
}

[[nodiscard]] schema::TranscriptionModelState to_schema(transcribe::ModelState state) {
    switch (state) {
        case transcribe::ModelState::Absent: return schema::TranscriptionModelState::ABSENT;
        case transcribe::ModelState::Downloading:
            return schema::TranscriptionModelState::DOWNLOADING;
        case transcribe::ModelState::Verifying:
            return schema::TranscriptionModelState::VERIFYING;
        case transcribe::ModelState::Loading: return schema::TranscriptionModelState::LOADING;
        case transcribe::ModelState::Ready: return schema::TranscriptionModelState::READY;
        case transcribe::ModelState::Failed: return schema::TranscriptionModelState::FAILED;
    }
    return schema::TranscriptionModelState::FAILED;
}

void write_transcript(schema::Transcript::Builder out, const transcribe::Transcript& in,
                      std::uint64_t dropped_before) {
    const transcribe::Utterance& heard = in.heard;
    out.setVrx(heard.vrx);
    out.setSequence(in.sequence);
    out.setSourceStart(heard.source_start);
    out.setSourceEnd(heard.source_end);
    out.setStartSample(heard.start_sample);
    out.setEndSample(heard.end_sample);
    out.setSampleRate(heard.sample_rate);
    out.setCenterHz(heard.center_hz);
    out.setLowHz(heard.low_hz);
    out.setHighHz(heard.high_hz);
    out.setMode(heard.mode);
    out.setText(in.text);
    out.setConfidence(in.confidence);
    out.setNoSpeechProb(in.no_speech_prob);
    out.setLatencyMs(in.latency_ms);
    out.setDroppedBefore(dropped_before);
    auto fields = out.initFields(static_cast<unsigned>(heard.fields.size()));
    for (unsigned i = 0; i < fields.size(); ++i) {
        fields[i].setKey(heard.fields[i].key);
        fields[i].getValue().setInteger(heard.fields[i].value);
    }
}

}  // namespace

void ServerImpl::set_transcription(bool on) {
    if (transcriber_ == nullptr) {
        return;
    }
    transcription_on_ = on;
    transcriber_->set_enabled(on);
    reconcile_transcripts();
}

void ServerImpl::write_transcription_status(schema::TranscriptionStatus::Builder out) const {
    out.setEnabled(transcription_on_);
    if (transcriber_ == nullptr) {
        out.setModelState(schema::TranscriptionModelState::ABSENT);
        out.setDetail("this engine was started without speech to text");
        return;
    }
    const transcribe::TranscriberStatus status = transcriber_->status();
    out.setModelState(to_schema(status.state));
    out.setModelName(status.model_name);
    out.setBytesDone(status.bytes_done);
    out.setBytesTotal(status.bytes_total);
    out.setDetail(status.detail);
    out.setBackend(status.backend);
    out.setReceivers(static_cast<std::uint32_t>(transcript_taps_.size()));
    out.setQueued(status.queued);
    out.setTranscribed(status.transcribed);
    out.setDropped(status.dropped);
    out.setRejected(status.rejected);
    out.setLastLatencyMs(status.last_latency_ms);
}

Status ServerImpl::set_vrx_transcribe(engine::VrxId vrx, TranscribeChoice choice) {
    auto status = engine_.vrx_status(vrx);
    if (!status) {
        return std::unexpected(status.error());
    }
    if (choice == TranscribeChoice::Auto) {
        transcribe_choices_.erase(vrx.value);
    } else {
        transcribe_choices_[vrx.value] = choice;
    }
    reconcile_transcripts();
    return {};
}

TranscribeChoice ServerImpl::transcribe_choice(engine::VrxId vrx) const {
    const auto found = transcribe_choices_.find(vrx.value);
    return found == transcribe_choices_.end() ? TranscribeChoice::Auto : found->second;
}

void ServerImpl::add_transcript_node(std::shared_ptr<TranscriptNode> node) {
    transcript_nodes_.push_back(std::move(node));
}

void ServerImpl::end_transcript_node(const std::shared_ptr<TranscriptNode>& node) {
    node->cancelled = true;
    std::erase(transcript_nodes_, node);
}

Status ServerImpl::attach_tap(engine::VrxId vrx, const engine::VrxStatus& status,
                              transcribe::SegmentBy by) {
    auto route = ensure_audio_route(vrx, status);
    if (!route) {
        return std::unexpected(route.error());
    }
    auto tap = std::make_shared<TranscriptTap>(vrx, by, engine::demod_name(status.params.demod));
    tap->owner = this;
    place_tap(*tap, status);
    {
        const std::scoped_lock held((*route)->lock);
        (*route)->tap = tap;
        if (!(*route)->carries_voice()) {
            (*route)->tap_lane = pick_lane();
            (*route)->tap_work = std::make_shared<const LaneWork>(
                [tap, load = load_](const engine::AudioChunk& chunk) {
                    const engine::LoadTimer timed(load->decode_ns);
                    const std::scoped_lock owned(tap->lock);
                    if (tap->owner != nullptr) {
                        tap->owner->feed_analog_tap(*tap, chunk);
                    }
                });
        }
    }
    transcript_taps_[vrx.value] = std::move(tap);
    return {};
}

void ServerImpl::detach_tap(engine::VrxId vrx, bool flush) {
    auto found = transcript_taps_.find(vrx.value);
    if (found == transcript_taps_.end()) {
        return;
    }
    const std::shared_ptr<TranscriptTap> tap = found->second;
    transcript_taps_.erase(found);

    std::shared_ptr<DecodeLane> lane;
    if (auto route = audio_routes_.find(vrx.value); route != audio_routes_.end()) {
        const std::scoped_lock held(route->second->lock);
        if (route->second->tap == tap) {
            route->second->tap = nullptr;
            route->second->tap_work = nullptr;
            lane = std::exchange(route->second->tap_lane, nullptr);
            if (lane == nullptr) {
                lane = route->second->lane;
            }
        }
    }

    // What was already posted is segmented before the flush, so the last
    // utterance is the whole of what the receiver delivered, on the argument
    // end_decode_route makes for its decoders.
    drain_lane(lane);
    {
        const std::scoped_lock owned(tap->lock);
        if (flush && tap->owner != nullptr) {
            tap->segmenter.flush(tap->closed);
            hand_over(*tap);
        }
        tap->owner = nullptr;
    }
    retire_audio_route(vrx);
}

void ServerImpl::place_tap(TranscriptTap& tap, const engine::VrxStatus& status) const {
    const engine::EngineInfo& info = engine_.info();
    const std::int64_t center = static_cast<std::int64_t>(info.source_center) +
                                static_cast<std::int64_t>(status.params.center);
    const std::scoped_lock held(tap.lock);
    tap.center_hz = center;
    tap.low_hz = center + static_cast<std::int64_t>(status.placement.granted_low);
    tap.high_hz = center + static_cast<std::int64_t>(status.placement.granted_high);
    tap.source_rate = static_cast<double>(info.source_rate);
}

void ServerImpl::reconcile_transcripts() {
    if (transcriber_ == nullptr) {
        return;
    }

    // Taps go on only once the recogniser can take what they cut, so a
    // download in progress costs the radio nothing.
    std::set<std::uint32_t> wanted;
    if (transcription_on_ && transcriber_->ready()) {
        for (const engine::VrxId id : engine_.vrx_ids()) {
            if (is_rds_companion(id)) {
                continue;
            }
            auto status = engine_.vrx_status(id);
            if (!status) {
                continue;
            }
            const auto by = segment_for(status->params, transcribe_choice(id));
            if (!by) {
                continue;
            }
            auto found = transcript_taps_.find(id.value);
            if (found != transcript_taps_.end() && found->second->by != *by) {
                // A squelch set or cleared changes how utterances are cut.
                detach_tap(id, true);
                found = transcript_taps_.end();
            }
            if (found == transcript_taps_.end()) {
                if (auto attached = attach_tap(id, *status, *by); !attached) {
                    continue;
                }
            } else {
                place_tap(*found->second, *status);
            }
            wanted.insert(id.value);
        }
    }

    std::vector<std::uint32_t> unwanted;
    for (const auto& entry : transcript_taps_) {
        if (!wanted.contains(entry.first)) {
            unwanted.push_back(entry.first);
        }
    }
    for (const std::uint32_t id : unwanted) {
        detach_tap(engine::VrxId{id}, true);
    }
}

void ServerImpl::feed_voice_tap(AudioRoute& route, const engine::AudioChunk& chunk,
                                std::uint32_t voice_rate) {
    // A decode lane, with route.lock held.
    if (route.tap == nullptr) {
        return;
    }
    TranscriptTap& tap = *route.tap;
    const std::scoped_lock held(tap.lock);
    if (tap.owner == nullptr) {
        return;
    }

    // The call's talkgroup and source, kept from the last chunk that carried
    // voice: the terminator that ends an utterance arrives after the call
    // state has moved on.
    if (route.voice_out.voiced && route.voice != nullptr) {
        const decode::P25CallState& call = route.voice->call();
        tap.fields.clear();
        tap.fields.push_back({"nac", call.network_access_code});
        if (call.talkgroup_id) {
            tap.fields.push_back({"talkgroup", *call.talkgroup_id});
        }
        if (call.source_id) {
            tap.fields.push_back({"source", *call.source_id});
        }
    }

    transcribe::SegmenterChunk in;
    in.samples = route.voice_out.samples;
    in.channels = 1;
    in.rate = voice_rate;
    in.start = route.voice_out.start;
    in.gate = route.voice_out.voiced;
    in.source_end = chunk.source_end;
    in.source_rate = tap.source_rate;
    in.tuning_epoch = chunk.tuning_epoch;
    tap.segmenter.push(in, tap.closed);
    hand_over(tap);
}

void ServerImpl::feed_analog_tap(TranscriptTap& tap, const engine::AudioChunk& chunk) {
    // A decode lane, with tap.lock held. `samples` and not `heard`: a lane's
    // copy carries the receiver's output only (DecodeLane::post), and the
    // transcriber levels each utterance itself.
    transcribe::SegmenterChunk in;
    in.samples = chunk.samples;
    in.channels = chunk.channels;
    in.rate = static_cast<std::uint32_t>(chunk.rate);
    in.start = chunk.start;
    in.gate = chunk.squelch_open;
    in.source_end = chunk.source_end;
    in.source_rate = tap.source_rate;
    in.tuning_epoch = chunk.tuning_epoch;
    tap.segmenter.push(in, tap.closed);
    hand_over(tap);
}

void ServerImpl::hand_over(TranscriptTap& tap) {
    // tap.lock held. The transcriber outlives every tap with an owner: stop()
    // clears the owners before it destroys the transcriber.
    if (tap.closed.empty()) {
        return;
    }
    const std::uint64_t now = engine::load_clock_ns();
    for (transcribe::Utterance& utterance : tap.closed) {
        utterance.vrx = tap.vrx.value;
        utterance.mode = tap.mode;
        utterance.center_hz = tap.center_hz;
        utterance.low_hz = tap.low_hz;
        utterance.high_hz = tap.high_hz;
        if (tap.by == transcribe::SegmentBy::Call) {
            utterance.fields = tap.fields;
        }
        utterance.closed_ns = now;
        transcriber_->submit(std::move(utterance));
    }
    tap.closed.clear();
}

void ServerImpl::on_transcript(transcribe::Transcript transcript) {
    // The recogniser's thread. Handed to the loop, which alone may touch a
    // capability, and the oldest goes first if the loop has fallen this far
    // behind, on the audio queue's argument.
    {
        const std::scoped_lock held(transcript_lock_);
        while (transcript_pending_.size() >= kTranscriptPendingDepth) {
            transcript_pending_.pop_front();
            ++transcript_pending_dropped_;
        }
        transcript_pending_.push_back(std::move(transcript));
    }
    wake_loop();
}

void ServerImpl::drain_transcripts() {
    std::deque<transcribe::Transcript> arrived;
    std::uint64_t lost = 0;
    {
        const std::scoped_lock held(transcript_lock_);
        arrived.swap(transcript_pending_);
        lost = std::exchange(transcript_pending_dropped_, 0);
    }
    if (arrived.empty() && lost == 0) {
        return;
    }

    std::erase_if(transcript_nodes_, [](const auto& node) { return node->cancelled; });
    for (const auto& node : transcript_nodes_) {
        node->dropped_before += lost;
        for (const transcribe::Transcript& transcript : arrived) {
            while (node->queue.size() >= kTranscriptQueueDepth) {
                node->queue.pop_front();
                ++node->dropped_before;
            }
            node->queue.push_back(transcript);
        }
        pump_transcript(node);
    }
}

void ServerImpl::pump_transcript(const std::shared_ptr<TranscriptNode>& node) {
    // One in flight per subscription, pump_decoded's rule.
    if (node->cancelled || node->in_flight || sends_ == nullptr || node->queue.empty()) {
        return;
    }
    transcribe::Transcript transcript = std::move(node->queue.front());
    node->queue.pop_front();
    const std::uint64_t dropped_before = std::exchange(node->dropped_before, 0);

    auto request = node->receiver.transcriptRequest();
    write_transcript(request.initTranscript(), transcript, dropped_before);
    node->in_flight = true;

    auto weak = node->weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [this, weak]() {
            if (auto live = weak.lock()) {
                live->in_flight = false;
                pump_transcript(live);
            }
        },
        [weak](kj::Exception&&) {
            // A receiver that threw or went is not coming back, on deliver's
            // argument for the spectrum.
            if (auto live = weak.lock()) {
                live->in_flight = false;
                live->cancelled = true;
            }
        }));
}

// ---------------------------------------------------------------------------
// Receiver events for clients
// ---------------------------------------------------------------------------

// emit_plugin_event's classification, from a client's side of the wire. A
// plugin is named because "plugin" alone tells an operator nothing about
// which of several opened the receiver, and the name is the one the plugin
// gave itself, which is what enginePlugins lists it under.
std::pair<schema::VrxOwnerKind, std::string> ServerImpl::vrx_owner_kind(
    std::uint64_t creator, std::uint64_t asker) const {
    if (creator == 0) {
        return {schema::VrxOwnerKind::ENGINE, {}};
    }
    if (creator == asker) {
        return {schema::VrxOwnerKind::THIS_SESSION, {}};
    }
    // P25 trunk following: adopted by a client the way a plugin's are.
    if (trunk_.session != 0 && creator == trunk_.session) {
        return {schema::VrxOwnerKind::PLUGIN, "trunk"};
    }
    for (const PluginSlot& slot : plugins_) {
        if (slot.session == creator) {
            return {schema::VrxOwnerKind::PLUGIN,
                    slot.runner == nullptr ? std::string{} : slot.runner->name()};
        }
    }
    return {schema::VrxOwnerKind::OTHER_SESSION, {}};
}

void ServerImpl::write_owned_vrx_status(schema::VrxStatus::Builder out,
                                        const engine::VrxStatus& status, const VrxOwner& owner,
                                        TranscribeChoice transcribe, bool transcribing,
                                        std::uint64_t asker) const {
    write_vrx_status(out, status);
    out.setCreatorSession(owner.session);
    out.setKept(owner.keep);
    out.setOwnedByCaller(owner.session != 0 && owner.session == asker);
    auto [kind, name] = vrx_owner_kind(owner.session, asker);
    out.setOwnerKind(kind);
    out.setOwnerName(kj::StringPtr(name.c_str()));

    switch (transcribe) {
        case TranscribeChoice::Auto: out.setTranscribe(schema::TranscribeChoice::AUTO); break;
        case TranscribeChoice::On: out.setTranscribe(schema::TranscribeChoice::ON); break;
        case TranscribeChoice::Off: out.setTranscribe(schema::TranscribeChoice::OFF); break;
    }
    out.setTranscribing(transcribing);
}

std::shared_ptr<const VrxEventItem> ServerImpl::capture_vrx(schema::VrxEventKind kind,
                                                            engine::VrxId vrx,
                                                            std::string reason) {
    auto item = std::make_shared<VrxEventItem>();
    item->kind = kind;
    item->vrx = vrx;
    item->owner = owner_of(vrx);
    item->reason = std::move(reason);
    if (kind != schema::VrxEventKind::REMOVED) {
        auto status = engine_.vrx_status(vrx);
        if (!status) {
            // Gone between the change and this read, which on the loop
            // thread means the engine took it on its own. Nothing is sent:
            // the removal that follows, when the server learns of it, is
            // the event that matters, and a status that is the engine's
            // refusal would be worse than none.
            return nullptr;
        }
        item->status = *std::move(status);
        item->transcribe = transcribe_choice(vrx);
        item->transcribing = transcribing(vrx);
    }
    return item;
}

void ServerImpl::add_vrx_event_node(const std::shared_ptr<VrxEventNode>& node) {
    // THE REPLAY, straight into the queue and not through enqueue's bound.
    // A subscriber that is ended for the size of the engine it joined could
    // never subscribe at all, and the receivers that exist are a list the
    // server already holds rather than a backlog a slow client built up.
    //
    // vrx_ids and not vrx_owners_, because a receiver the hosting process
    // added has no ownership record and is still a receiver a client should
    // see. RDS companions are left out for the reason vrxIds leaves them out.
    for (const engine::VrxId id : engine_.vrx_ids()) {
        if (is_rds_companion(id)) {
            continue;
        }
        if (auto item = capture_vrx(schema::VrxEventKind::ADDED, id)) {
            node->known.insert(id.value);
            node->queue.push_back(std::move(item));
        }
    }
    vrx_event_nodes_.push_back(node);
    pump_vrx_events(node);
}

void ServerImpl::end_vrx_event_node(const std::shared_ptr<VrxEventNode>& node) {
    node->cancelled = true;
    std::erase(vrx_event_nodes_, node);
}

void ServerImpl::announce_vrx_added(engine::VrxId vrx) {
    // record_vrx is reached by a client's addVrx and a plugin's add_vrx and
    // by nothing else. open_rds adds its companions straight to the engine,
    // which is what keeps them out of here; the check is for the day that
    // changes.
    if (vrx_event_nodes_.empty() || is_rds_companion(vrx)) {
        return;
    }
    auto item = capture_vrx(schema::VrxEventKind::ADDED, vrx);
    if (item == nullptr) {
        return;
    }
    const auto nodes = vrx_event_nodes_;
    for (const auto& node : nodes) {
        node->known.insert(vrx.value);
        enqueue_vrx_event(node, item);
    }
}

void ServerImpl::announce_vrx_changed(engine::VrxId vrx) {
    if (vrx_event_nodes_.empty()) {
        return;
    }
    auto item = capture_vrx(schema::VrxEventKind::CHANGED, vrx);
    if (item == nullptr) {
        return;
    }
    const auto nodes = vrx_event_nodes_;
    for (const auto& node : nodes) {
        if (node->known.contains(vrx.value)) {
            enqueue_vrx_event(node, item);
        }
    }
}

void ServerImpl::announce_vrx_removed(engine::VrxId vrx, kj::StringPtr reason) {
    if (vrx_event_nodes_.empty()) {
        return;
    }
    std::shared_ptr<const VrxEventItem> item;
    // A copy of the list, because enqueue ends a subscriber that has fallen
    // too far behind and ending one erases it from the list.
    const auto nodes = vrx_event_nodes_;
    for (const auto& node : nodes) {
        if (node->known.erase(vrx.value) == 0) {
            continue;
        }
        if (item == nullptr) {
            // Built once and only when somebody knew the receiver, so a
            // companion's removal costs nothing.
            item = capture_vrx(schema::VrxEventKind::REMOVED, vrx,
                               std::string(reason.cStr(), reason.size()));
        }
        enqueue_vrx_event(node, item);
    }
}

void ServerImpl::enqueue_vrx_event(const std::shared_ptr<VrxEventNode>& node,
                                   std::shared_ptr<const VrxEventItem> item) {
    if (node->cancelled) {
        return;
    }
    if (node->queue.size() < kVrxEventQueueDepth) {
        node->queue.push_back(std::move(item));
        pump_vrx_events(node);
        return;
    }

    // ENDED AND NOT THINNED, on the schema's argument: evicting the oldest,
    // which is what the transcript queue does, would sooner or later evict a
    // removed and leave the client a receiver that does not exist. Ending it
    // says so, and subscribing again replays the truth. The ended() goes out
    // behind whatever call is in flight, since calls on one capability are
    // delivered in order, and no event follows it.
    node->queue.clear();
    node->known.clear();
    end_vrx_event_node(node);
    if (sends_ == nullptr) {
        return;
    }
    const std::string reason = std::format(
        "this subscriber fell more than {} receiver events behind, so the engine ended the "
        "subscription rather than drop one. Subscribe again for the receivers as they are now",
        kVrxEventQueueDepth);
    auto request = node->receiver.endedRequest();
    request.setReason(kj::StringPtr(reason.c_str()));
    sends_->add(request.send().ignoreResult().catch_([](kj::Exception&&) {}));
}

void ServerImpl::pump_vrx_events(const std::shared_ptr<VrxEventNode>& node) {
    // One in flight per subscription, pump_transcript's rule, which is also
    // what keeps the events in order.
    if (node->cancelled || node->in_flight || sends_ == nullptr || node->queue.empty()) {
        return;
    }
    const std::shared_ptr<const VrxEventItem> item = std::move(node->queue.front());
    node->queue.pop_front();

    auto request = node->receiver.eventRequest();
    auto out = request.initEvent();
    out.setKind(item->kind);
    out.setVrx(item->vrx.value);
    auto [kind, name] = vrx_owner_kind(item->owner.session, node->session);
    out.setOwner(kind);
    out.setOwnerName(kj::StringPtr(name.c_str()));
    if (item->status) {
        write_owned_vrx_status(out.initStatus(), *item->status, item->owner, item->transcribe,
                               item->transcribing, node->session);
    }
    out.setReason(kj::StringPtr(item->reason.c_str()));
    node->in_flight = true;

    auto weak = node->weak_from_this();
    sends_->add(request.send().ignoreResult().then(
        [this, weak]() {
            if (auto live = weak.lock()) {
                live->in_flight = false;
                pump_vrx_events(live);
            }
        },
        [this, weak](kj::Exception&&) {
            // A receiver that threw or went is not coming back, on deliver's
            // argument for the spectrum. Taken off the list as well as
            // marked, since unlike a transcript node nothing else sweeps it.
            if (auto live = weak.lock()) {
                live->in_flight = false;
                end_vrx_event_node(live);
            }
        }));
}

// ---------------------------------------------------------------------------
// Receiver and front-end changes, shared by clients and plugins
// ---------------------------------------------------------------------------

Status ServerImpl::after_vrx_retuned(engine::VrxId vrx, const engine::VrxParams& params) {
    // After the retune and only if it took. A receiver that moved is pointed
    // at a different transmitter, and PS, RadioText, the AF list and the PI
    // are that station's rather than this one's: keeping them would assemble
    // one station's text over another's, character by character, with the
    // A/B flag saying nothing changed.
    //
    // Every retune and not only one that moved the centre. The engine takes a
    // whole VrxParams and this server cannot tell "the same frequency, a wider
    // filter" from "a hundred kilohertz away" without keeping its own copy of
    // what was there, and a copy that went stale would keep the wrong
    // station's text at the one moment it matters. A client that retunes
    // without meaning to pays a reacquisition.
    //
    // The engine only QUEUED the retune, so this clears the decoder AND
    // fences the sample path against the frames the old tuning already
    // produced. reset_rds_for_vrx has why the clearing alone was not enough.
    //
    // The status is read HERE and AFTER the retune, which is the whole of the
    // fence: VrxStatus::tuning_epoch is the epoch this receiver's chunks will
    // carry once the graph has applied everything queued for it, so it is the
    // number the decoder waits to see. Reading it before the retune would
    // fence against the tuning being left.
    // Tuning the control channel's receiver anywhere else, or to another
    // mode, ends following outright. A follower reading another channel's
    // blocks, or none, would only keep its receivers on stale grants.
    // A nudge under half a 12.5 kHz channel, fine tuning or AFT, is not a
    // move.
    if (trunk_.control && *trunk_.control == vrx) {
        const std::int64_t hz = static_cast<std::int64_t>(engine_.info().source_center) +
                                static_cast<std::int64_t>(params.center);
        if (params.demod != engine::Demod::P25p1 || std::llabs(hz - trunk_.control_hz) > 6250) {
            trunk_stop("the control channel's receiver was retuned");
        } else {
            trunk_.control_hz = hz;
        }
    }

    auto status = engine_.vrx_status(vrx);
    if (!status) {
        return std::unexpected(status.error());
    }
    retune_rds_companion(vrx, params);
    reset_rds_for_vrx(vrx, status->tuning_epoch);

    // Every event decoder on the receiver too, on the same fence and for the
    // same reason: a P25 header half from one transmitter and half from
    // another decodes to a talkgroup neither of them sent.
    reset_decoded_for_vrx(vrx, *status);

    // And a P25 receiver's voice, which is a decoder in an audio route.
    reset_audio_for_vrx(vrx, status->tuning_epoch);
    follow_signal_decoder(vrx);

    emit_plugin_event(vrx_event(RV_ENGINE_EVENT_VRX_CHANGED, vrx), vrx);
    announce_vrx_changed(vrx);
    return {};
}

Expected<engine::SourceRetune> ServerImpl::retune_source(std::int64_t wanted,
                                                         std::vector<std::string>& reasons) {
    flush_capture_annotations();
    auto landed = engine_.set_source_center(wanted);
    if (!landed) {
        return std::unexpected(landed.error());
    }
    after_source_retuned(*landed, reasons);
    return *std::move(landed);
}

void ServerImpl::follow_engine_retunes() {
    // A capture replay crossing into a segment recorded at another centre.
    // The engine has already moved and removed what it had to on its delivery
    // thread; what is left is everything above it, the same as a retune a
    // client asked for. The annotator is flushed late rather than before the
    // change, which is the best a retune nobody here started allows: the
    // tracks it holds were measured against the old centre and must not be
    // written onto the new one.
    std::vector<std::string> reasons;
    for (const engine::SourceRetune& landed : engine_.take_followed_retunes()) {
        flush_capture_annotations();
        after_source_retuned(landed, reasons);
    }
}

void ServerImpl::after_source_retuned(const engine::SourceRetune& landed,
                                      std::vector<std::string>& reasons) {
    // Trunk following ends here rather than at the next drain when the move
    // left the control channel outside the span.
    if (trunk_.control) {
        const engine::EngineInfo info = engine_.info();
        const auto centre = static_cast<std::int64_t>(info.source_center);
        const auto half = static_cast<std::int64_t>(info.source_rate) / 2;
        if (info.source_rate == 0 || trunk_.control_hz < centre - half ||
            trunk_.control_hz > centre + half) {
            trunk_stop("the control channel is outside the span");
        }
    }
    // Every receiver the engine removed gets the cleanup removeVrx gives one,
    // because it has been removed just as surely. Before 2026-09-23 this
    // answer was discarded and none of that happened: an audio subscriber
    // went quiet with no ended(), which is what a shut squelch sounds like,
    // and the RDS route, the decoder routes and the ownership record stayed
    // behind. The reason names both frequencies, since the operator knows the
    // receiver by where it was and the retune by where it went.
    //
    // The engine's own sentence where it gave one, because the span is no
    // longer the only cause: a receiver still inside it is removed when its
    // new place in a channel needs a filter the graph will not swap in place,
    // and saying "outside the span" then would be false.
    reasons.clear();
    reasons.reserve(landed.removed.size());
    for (const engine::RetuneRemoval& gone : landed.removed) {
        std::string reason =
            !gone.reason.empty()
                ? gone.reason
                : std::format("the front end was retuned to {} Hz and the engine removed the "
                              "receiver at {} Hz",
                              landed.center, gone.frequency);
        after_vrx_removed(gone.id, kj::StringPtr(reason.c_str()));
        reasons.push_back(std::move(reason));
    }

    // After the tune and only if it took. The engine has already moved every
    // receiver's tuning epoch; this is the half above the engine, which is the
    // detector's tracks and the decoders' accumulated stations.
    forget_across_retune();

    ++source_retunes_;
    plugin::Event event;
    event.type = RV_ENGINE_EVENT_SOURCE_RETUNED;
    event.center_hz = static_cast<std::int64_t>(landed.center);
    event.epoch = source_retunes_;
    for (const engine::RetuneRemoval& gone : landed.removed) {
        std::uint32_t cause = RV_ENGINE_REMOVED_OTHER;
        switch (gone.cause) {
            case engine::RetuneCause::OutsideSpan: cause = RV_ENGINE_REMOVED_OUTSIDE_SPAN; break;
            case engine::RetuneCause::Unplaceable: cause = RV_ENGINE_REMOVED_UNPLACEABLE; break;
            case engine::RetuneCause::ShapeChanged: cause = RV_ENGINE_REMOVED_SHAPE; break;
        }
        event.removed.push_back(plugin::EventRemoved{
            .vrx = gone.id.value,
            .cause = cause,
            .frequency_hz = static_cast<std::int64_t>(gone.frequency)});
    }
    // The first sample at the new centre for a retune the stream carried;
    // zero from set_source_center, which the event has always sent.
    event.start_sample = landed.at;
    emit_plugin_event(event);
}

// ---------------------------------------------------------------------------
// Engine plugins
// ---------------------------------------------------------------------------

namespace {

[[nodiscard]] plugin::Event decoded_event(const DecodedMessage& message) {
    plugin::Event event;
    event.type = RV_ENGINE_EVENT_DECODED;
    event.vrx = static_cast<std::uint32_t>(message.vrx);
    event.decoder = message.decoder;
    event.kind = message.kind;
    event.start_sample = message.start_sample;
    event.end_sample = message.end_sample;
    event.sample_rate = static_cast<std::uint32_t>(message.sample_rate);
    event.sequence = message.sequence;
    event.dropped_before = message.dropped_before;
    event.text = message.text;
    event.fields.reserve(message.fields.size());
    for (const DecodedField& field : message.fields) {
        plugin::EventField out;
        out.key = field.key;
        if (const std::int64_t* value = field.integer(); value != nullptr) {
            out.type = RV_ENGINE_FIELD_INT;
            out.int_value = *value;
        } else if (const double* real = field.real(); real != nullptr) {
            out.type = RV_ENGINE_FIELD_DOUBLE;
            out.double_value = *real;
        } else if (const bool* flag = field.flag(); flag != nullptr) {
            out.type = RV_ENGINE_FIELD_BOOL;
            out.bool_value = *flag;
        } else if (const std::string* text = field.text(); text != nullptr) {
            out.type = RV_ENGINE_FIELD_TEXT;
            out.text = *text;
        } else if (const std::vector<std::uint8_t>* bytes = field.bytes(); bytes != nullptr) {
            out.type = RV_ENGINE_FIELD_BYTES;
            out.bytes = *bytes;
        }
        event.fields.push_back(std::move(out));
    }
    return event;
}

[[nodiscard]] std::string_view log_level_name(std::uint32_t level) {
    switch (level) {
        case RV_ENGINE_LOG_DEBUG: return "debug";
        case RV_ENGINE_LOG_INFO: return "info";
        case RV_ENGINE_LOG_WARN: return "warn";
        case RV_ENGINE_LOG_ERROR: return "error";
        default: return "log";
    }
}

}  // namespace

void ServerImpl::start_plugins(const ServerOptions& options) {
    engine_plugins_ = options.engine_plugins;
    plugin_log_ = options.plugin_log;
    if (engine_plugins_ == nullptr) {
        return;
    }

    // Every slot exists, with its session, before the first runner starts,
    // because a plugin may issue a command from create and the loop that runs
    // it reads the slot.
    const auto modules = engine_plugins_->modules();
    plugins_.reserve(modules.size());
    for (std::size_t i = 0; i < modules.size(); ++i) {
        PluginSlot slot;
        slot.session = open_session();
        plugins_.push_back(std::move(slot));
    }
    // Converted here, where the private base is accessible, and not inside
    // make_unique, where it is not.
    plugin::CommandSink& sink = *this;
    for (std::size_t i = 0; i < modules.size(); ++i) {
        plugins_[i].runner = std::make_unique<plugin::EnginePluginRunner>(modules[i], i, sink);
    }

    // What already exists, so a plugin does not have to tell a quiet engine
    // from one it joined late. The ABI header promises this replay. Queued
    // behind create, on the plugin's own thread, before the loop starts and
    // anything can change.
    if (engine_.has_source()) {
        plugin::Event opened;
        opened.type = RV_ENGINE_EVENT_SOURCE_OPENED;
        opened.center_hz = static_cast<std::int64_t>(engine_.info().source_center);
        emit_plugin_event(opened);
        for (const engine::VrxId id : engine_.vrx_ids()) {
            emit_plugin_event(vrx_event(RV_ENGINE_EVENT_VRX_ADDED, id), id);
        }
    }
}

void ServerImpl::stop_plugins() {
    {
        const std::scoped_lock held(plugin_command_lock_);
        plugin_commands_closed_ = true;
        plugin_commands_.clear();
    }
    // Stopped and not destroyed: a decode lane may still be inside a forward
    // closure that names a runner, and posting to a stopped one is a no-op.
    // They go with the server.
    for (PluginSlot& slot : plugins_) {
        if (slot.runner != nullptr) {
            slot.runner->stop();
        }
    }
}

bool ServerImpl::plugin_running(std::size_t index) const {
    return index < plugins_.size() && plugins_[index].runner != nullptr &&
           plugins_[index].runner->running();
}

std::int32_t ServerImpl::post_command(plugin::Command command) {
    {
        const std::scoped_lock held(plugin_command_lock_);
        if (plugin_commands_closed_) {
            return RV_ENGINE_PLUGIN_ERR_STOPPED;
        }
        if (plugin_commands_.size() >= kPluginCommandDepth) {
            return RV_ENGINE_PLUGIN_ERR_QUEUE_FULL;
        }
        plugin_commands_.push_back(std::move(command));
    }
    wake_loop();
    return RV_ENGINE_PLUGIN_OK;
}

void ServerImpl::plugin_log(std::size_t plugin, std::uint32_t level, std::string message) {
    if (!plugin_log_ || engine_plugins_ == nullptr) {
        return;
    }
    // By file name and not by the runner's name: a plugin can log from
    // create, before its runner has been stored anywhere this thread may read.
    const auto modules = engine_plugins_->modules();
    const std::string who =
        plugin < modules.size() ? plugin::module_file_name(*modules[plugin]) : "a plugin";
    plugin_log_(std::format("plugin {} {}: {}", who, log_level_name(level), message));
}

void ServerImpl::drain_plugin_commands() {
    std::deque<plugin::Command> batch;
    {
        const std::scoped_lock held(plugin_command_lock_);
        batch.swap(plugin_commands_);
    }
    for (plugin::Command& command : batch) {
        run_plugin_command(command);
    }
}

Status ServerImpl::plugin_owns(std::size_t plugin, std::uint32_t vrx) const {
    const VrxOwner owner = owner_of(engine::VrxId{vrx});
    if (owner.session != plugins_[plugin].session) {
        return fail(std::format("receiver {} was not opened by this plugin, and a plugin may "
                                "only remove or retune the receivers it opened",
                                vrx));
    }
    return {};
}

void ServerImpl::set_plugin_receivers(bool allowed) {
    plugin_receivers_allowed_ = allowed;
    if (allowed) {
        return;
    }
    for (const engine::VrxId id : engine_.vrx_ids()) {
        const std::uint64_t session = owner_of(id).session;
        const bool plugins =
            std::any_of(plugins_.begin(), plugins_.end(),
                        [session](const PluginSlot& slot) { return slot.session == session; }) ||
            (trunk_.session != 0 && session == trunk_.session);  // P25 trunk following
        if (plugins && engine_.remove_vrx(id)) {
            after_vrx_removed(id, "plugin receivers were switched off for the client's auto DV");
        }
    }
}

Expected<std::uint32_t> ServerImpl::plugin_add_vrx(std::size_t plugin,
                                                   const plugin::AddVrxCommand& command) {
    auto demod = engine::demod_from_name(command.demod);
    if (!demod) {
        return std::unexpected(demod.error());
    }
    if (!plugin_receivers_allowed_) {
        return fail("plugin receivers are switched off while the client's auto DV is on");
    }
    // The built-in follower and a trunking plugin would both open a p25p1 receiver
    // per voice grant. With both on one control channel every call would be
    // opened twice, so while the follower runs it owns P25 voice: a plugin's
    // p25p1 receiver is refused, and trunk_follow removes the ones already
    // open. The plugin goes back to working when following stops.
    if (*demod == engine::Demod::P25p1 && trunk_.control) {
        return fail("the engine's own P25 trunk follower is running, and it opens the p25p1 "
                    "receivers while it does");
    }
    engine::VrxParams params;
    params.demod = *demod;
    params.center = static_cast<dsp::Hertz>(
        command.center_hz - static_cast<std::int64_t>(engine_.info().source_center));
    // Zero passes through as zero, which the engine reads as the mode's own
    // default passband, exactly as it does from addVrx.
    params.bandwidth = static_cast<dsp::Hertz>(command.bandwidth_hz);
    auto id = engine_.add_vrx(params);
    if (!id) {
        return std::unexpected(id.error());
    }
    record_vrx(*id, plugins_[plugin].session, false);
    return id->value;
}

Status ServerImpl::plugin_subscribe(std::size_t plugin,
                                    const plugin::SubscribeDecodedCommand& command) {
    const engine::VrxId id{command.vrx};
    auto status = engine_.vrx_status(id);
    if (!status) {
        return std::unexpected(status.error());
    }
    auto spec = resolve_decoder(engine_, id, *status, command.decoder);
    if (!spec) {
        return std::unexpected(spec.error());
    }

    PluginSlot& slot = plugins_[plugin];
    auto key = std::make_pair(command.vrx, std::string((*spec)->name));
    if (auto found = slot.decoded.find(key);
        found != slot.decoded.end() && !found->second->cancelled) {
        return {};
    }

    auto node = std::make_shared<DecodedNode>(schema::DecodedReceiver::Client(nullptr), id,
                                              (*spec)->name);
    plugin::EnginePluginRunner* const runner = slot.runner.get();
    node->forward = [runner](const DecodedMessage& message) {
        runner->post(decoded_event(message));
    };
    node->on_ended = [runner, vrx = command.vrx,
                      decoder = std::string((*spec)->name)](std::string_view why) {
        plugin::Event event;
        event.type = RV_ENGINE_EVENT_DECODED_ENDED;
        event.vrx = vrx;
        event.decoder = decoder;
        event.text = std::string(why);
        runner->post(std::move(event));
    };
    if (auto added = add_decoded(node, *status, **spec); !added) {
        return added;
    }
    slot.decoded[std::move(key)] = std::move(node);
    return {};
}

Status ServerImpl::plugin_unsubscribe(std::size_t plugin,
                                      const plugin::UnsubscribeDecodedCommand& command) {
    PluginSlot& slot = plugins_[plugin];

    // The name the subscription was filed under, which for "" is whatever
    // the receiver's mode resolved to when it was made. A receiver that has
    // gone ended its subscriptions already, so the exact name is all that is
    // left to look for.
    std::string name = command.decoder;
    if (name.empty()) {
        if (auto status = engine_.vrx_status(engine::VrxId{command.vrx}); status) {
            if (auto spec = resolve_decoder(engine_, engine::VrxId{command.vrx}, *status, name);
                spec) {
                name = std::string((*spec)->name);
            }
        }
    }

    const auto found = slot.decoded.find(std::make_pair(command.vrx, name));
    if (found == slot.decoded.end()) {
        return fail(std::format("this plugin has no subscription to the {} decoder on receiver {}",
                                name.empty() ? std::string("default") : name, command.vrx));
    }
    auto node = std::move(found->second);
    slot.decoded.erase(found);
    if (!node->cancelled) {
        // Asked for, so no DECODED_ENDED follows: the result says it.
        node->ended_sent = true;
        end_decoded(node);
    }
    return {};
}

void ServerImpl::run_plugin_command(plugin::Command& command) {
    if (command.plugin >= plugins_.size() || plugins_[command.plugin].runner == nullptr) {
        return;
    }
    const std::size_t who = command.plugin;

    plugin::Event result;
    result.type = RV_ENGINE_EVENT_COMMAND_RESULT;
    result.request_tag = command.tag;
    bool not_owner = false;

    Status outcome = std::visit(
        [&](auto& body) -> Status {
            using Body = std::decay_t<decltype(body)>;
            if constexpr (std::is_same_v<Body, plugin::AddVrxCommand>) {
                auto id = plugin_add_vrx(who, body);
                if (!id) {
                    return std::unexpected(id.error());
                }
                result.vrx = *id;
                return {};
            } else if constexpr (std::is_same_v<Body, plugin::RemoveVrxCommand>) {
                result.vrx = body.vrx;
                if (auto owned = plugin_owns(who, body.vrx); !owned) {
                    not_owner = true;
                    return owned;
                }
                const engine::VrxId id{body.vrx};
                if (auto removed = engine_.remove_vrx(id); !removed) {
                    return removed;
                }
                after_vrx_removed(id, "the plugin that opened this receiver removed it");
                return {};
            } else if constexpr (std::is_same_v<Body, plugin::SetVrxCenterCommand>) {
                result.vrx = body.vrx;
                if (auto owned = plugin_owns(who, body.vrx); !owned) {
                    not_owner = true;
                    return owned;
                }
                const engine::VrxId id{body.vrx};
                auto status = engine_.vrx_status(id);
                if (!status) {
                    return std::unexpected(status.error());
                }
                engine::VrxParams params = status->params;
                params.center = static_cast<dsp::Hertz>(
                    body.center_hz - static_cast<std::int64_t>(engine_.info().source_center));
                if (auto applied = engine_.set_vrx_params(id, params); !applied) {
                    return applied;
                }
                return after_vrx_retuned(id, params);
            } else if constexpr (std::is_same_v<Body, plugin::SetSourceCenterCommand>) {
                std::vector<std::string> reasons;
                auto landed = retune_source(body.center_hz, reasons);
                if (!landed) {
                    return std::unexpected(landed.error());
                }
                result.center_hz = static_cast<std::int64_t>(landed->center);
                return {};
            } else if constexpr (std::is_same_v<Body, plugin::SubscribeDecodedCommand>) {
                result.vrx = body.vrx;
                result.decoder = body.decoder;
                return plugin_subscribe(who, body);
            } else {
                result.vrx = body.vrx;
                result.decoder = body.decoder;
                return plugin_unsubscribe(who, body);
            }
        },
        command.body);

    if (outcome) {
        result.result_code = RV_ENGINE_PLUGIN_OK;
    } else {
        result.result_code =
            not_owner ? RV_ENGINE_PLUGIN_ERR_NOT_OWNER : RV_ENGINE_PLUGIN_ERR_REFUSED;
        result.text = outcome.error().message;
    }
    plugins_[who].runner->post(std::move(result));
}

plugin::Event ServerImpl::vrx_event(std::uint32_t type, engine::VrxId vrx) const {
    plugin::Event event;
    event.type = type;
    event.vrx = vrx.value;
    if (auto status = engine_.vrx_status(vrx); status) {
        event.vrx_center_hz = static_cast<std::int64_t>(engine_.info().source_center) +
                              static_cast<std::int64_t>(status->params.center);
        event.bandwidth_hz = static_cast<std::uint32_t>(status->params.bandwidth);
        event.demod = engine::demod_name(status->params.demod);
    }
    return event;
}

void ServerImpl::emit_plugin_event(const plugin::Event& event,
                                   std::optional<engine::VrxId> about) {
    if (plugins_.empty()) {
        return;
    }
    std::uint64_t owner_session = 0;
    if (about) {
        owner_session = owner_of(*about).session;
    }
    for (const PluginSlot& slot : plugins_) {
        if (slot.runner == nullptr) {
            continue;
        }
        plugin::Event copy = event;
        if (about) {
            if (owner_session == 0) {
                copy.owner = RV_ENGINE_OWNER_HOST;
            } else if (owner_session == slot.session) {
                copy.owner = RV_ENGINE_OWNER_THIS_PLUGIN;
            } else if (std::ranges::any_of(plugins_, [&](const PluginSlot& other) {
                           return other.session == owner_session;
                       })) {
                copy.owner = RV_ENGINE_OWNER_OTHER_PLUGIN;
            } else {
                copy.owner = RV_ENGINE_OWNER_CLIENT;
            }
        }
        slot.runner->post(std::move(copy));
    }
}

// ---------------------------------------------------------------------------
// P25 trunk following
// ---------------------------------------------------------------------------
//
// The decisions are core/engine/trunk_follower.h's; this is the plumbing that
// feeds it decoded messages and carries out what it asks. Its receivers are
// opened under a session of their own, the way a plugin's are, so the client
// adopts them, auto DV switches them off and no client session ending takes
// them.

double ServerImpl::trunk_now() const {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - trunk_.epoch).count();
}

Expected<std::shared_ptr<DecodedNode>> ServerImpl::trunk_subscribe(engine::VrxId vrx) {
    auto status = engine_.vrx_status(vrx);
    if (!status) {
        return std::unexpected(status.error());
    }
    auto spec = resolve_decoder(engine_, vrx, *status, "p25p1");
    if (!spec) {
        return std::unexpected(spec.error());
    }
    auto node = std::make_shared<DecodedNode>(schema::DecodedReceiver::Client(nullptr), vrx,
                                              (*spec)->name);
    // Bounded: a control channel sends a few dozen blocks a second and the
    // loop drains every wakeup, so a full inbox is a stalled loop, and the
    // follower heals from the next grants.
    node->forward = [this, inbox = trunk_.inbox](const DecodedMessage& message) {
        {
            const std::scoped_lock held(inbox->lock);
            if (inbox->messages.size() >= 4096) {
                inbox->messages.pop_front();
            }
            inbox->messages.push_back(message);
        }
        wake_loop();
    };
    const bool control = trunk_.control && *trunk_.control == vrx;
    node->on_ended = [inbox = trunk_.inbox, control](std::string_view) {
        if (control) {
            const std::scoped_lock held(inbox->lock);
            inbox->control_ended = true;
        }
    };
    if (auto added = add_decoded(node, *status, **spec); !added) {
        return std::unexpected(added.error());
    }
    return node;
}

Status ServerImpl::trunk_follow(engine::VrxId control, bool on, std::uint32_t max) {
    if (max != 0) {
        trunk_.max_followers = std::min<std::uint32_t>(max, 16);
    }
    if (!on) {
        trunk_stop("following was switched off");
        return {};
    }
    auto status = engine_.vrx_status(control);
    if (!status) {
        return std::unexpected(status.error());
    }
    if (status->params.demod != engine::Demod::P25p1) {
        return fail(std::format("receiver {} is not a p25p1 receiver, and a control channel is "
                                "followed through its p25p1 decoder",
                                control.value));
    }
    if (trunk_.control) {
        trunk_stop("following moved to another control channel");
    }
    if (trunk_.session == 0) {
        trunk_.session = open_session();
    }
    // A fresh inbox, so a decoder callback still in flight from an earlier
    // run lands in one nobody reads instead of ending this one.
    trunk_.inbox = std::make_shared<TrunkInbox>();
    ++trunk_.generation;
    trunk_.control = control;
    trunk_.control_hz = static_cast<std::int64_t>(engine_.info().source_center) +
                        static_cast<std::int64_t>(status->params.center);
    auto node = trunk_subscribe(control);
    if (!node) {
        trunk_.control.reset();
        return std::unexpected(node.error());
    }
    trunk_.control_node = *std::move(node);

    // See plugin_add_vrx: the follower and a plugin never both follow. The
    // control channel itself stays even when a plugin opened it.
    for (const engine::VrxId id : engine_.vrx_ids()) {
        if (id == control) {
            continue;
        }
        const std::uint64_t session = owner_of(id).session;
        const bool plugin =
            std::any_of(plugins_.begin(), plugins_.end(),
                        [session](const PluginSlot& slot) { return slot.session == session; });
        auto vrx = engine_.vrx_status(id);
        if (plugin && vrx && vrx->params.demod == engine::Demod::P25p1 && engine_.remove_vrx(id)) {
            after_vrx_removed(id, "the engine's own P25 trunk follower took over P25 voice");
        }
    }

    engine::TrunkSettings settings;
    settings.max_followers = trunk_.max_followers;
    trunk_.follower = std::make_unique<engine::TrunkFollower>(settings);
    trunk_.epoch = std::chrono::steady_clock::now();
    trunk_.epoch_wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
    trunk_.follower->set_rules(trunk_.rules, 0.0);
    trunk_.reader.reset();
    trunk_.span.reset();
    trunk_.tsbks = 0;
    trunk_.grants = 0;
    trunk_.note.clear();
    return {};
}

Status ServerImpl::set_trunk_rules(engine::TrunkRules rules) {
    trunk_.rules = std::move(rules);
    if (trunk_.follower != nullptr && trunk_.control) {
        trunk_.follower->set_rules(trunk_.rules, trunk_now());
        trunk_apply();
    }
    return {};
}

void ServerImpl::trunk_stop(const std::string& reason) {
    if (!trunk_.control) {
        return;
    }
    if (trunk_.control_node != nullptr && !trunk_.control_node->cancelled) {
        trunk_.control_node->ended_sent = true;
        end_decoded(trunk_.control_node);
    }
    trunk_.control_node.reset();
    trunk_.control.reset();
    if (trunk_.follower != nullptr) {
        trunk_.follower->stop(reason, trunk_now());
        trunk_apply();
    }
    // Any follower receiver the releases above did not reach goes too, so
    // the next start begins from nothing.
    std::vector<std::uint64_t> left;
    for (const auto& [vrx, node] : trunk_.voice_nodes) {
        left.push_back(vrx);
    }
    trunk_.voice_nodes.clear();
    for (const std::uint64_t vrx : left) {
        const engine::VrxId id{static_cast<std::uint32_t>(vrx)};
        if (engine_.remove_vrx(id)) {
            after_vrx_removed(id, "trunk following stopped");
        }
    }
    trunk_.follower.reset();
    trunk_.reader.reset();
    trunk_.span.reset();
    trunk_.tsbks = 0;
    trunk_.grants = 0;
    trunk_.inbox = std::make_shared<TrunkInbox>();
    trunk_.note = reason;
    ++trunk_.generation;
}

void ServerImpl::trunk_vrx_removed(engine::VrxId vrx) {
    if (trunk_.control && *trunk_.control == vrx) {
        trunk_.control_node.reset();  // its decoder ends with the receiver
        trunk_stop("the control channel's receiver was removed");
        return;
    }
    const auto node = trunk_.voice_nodes.find(vrx.value);
    if (node == trunk_.voice_nodes.end()) {
        return;
    }
    trunk_.voice_nodes.erase(node);
    if (trunk_.follower != nullptr) {
        trunk_.follower->vrx_gone(vrx.value, trunk_now());
    }
}

void ServerImpl::trunk_apply() {
    // Carrying out one action can produce another, an Open landing for a call
    // that ended in the meantime among them, so this runs until none is left.
    for (auto actions = trunk_.follower->take_actions(); !actions.empty();
         actions = trunk_.follower->take_actions()) {
        for (const engine::TrunkAction& action : actions) {
            const auto source_center = static_cast<std::int64_t>(engine_.info().source_center);
            switch (action.kind) {
                case engine::TrunkAction::Kind::Open: {
                    if (!plugin_receivers_allowed_) {
                        trunk_.follower->open_failed(action.call, trunk_now());
                        break;
                    }
                    engine::VrxParams params;
                    params.demod = engine::Demod::P25p1;
                    params.center = static_cast<dsp::Hertz>(action.frequency_hz - source_center);
                    auto id = engine_.add_vrx(params);
                    if (!id) {
                        trunk_.follower->open_failed(action.call, trunk_now());
                        break;
                    }
                    record_vrx(*id, trunk_.session, false);
                    if (auto node = trunk_subscribe(*id); node) {
                        trunk_.voice_nodes[id->value] = *std::move(node);
                    }
                    trunk_.follower->opened(action.call, id->value);
                    break;
                }
                case engine::TrunkAction::Kind::Retune: {
                    const engine::VrxId id{static_cast<std::uint32_t>(action.vrx)};
                    Status moved = [&]() -> Status {
                        auto status = engine_.vrx_status(id);
                        if (!status) {
                            return std::unexpected(status.error());
                        }
                        engine::VrxParams params = status->params;
                        params.center =
                            static_cast<dsp::Hertz>(action.frequency_hz - source_center);
                        if (auto applied = engine_.set_vrx_params(id, params); !applied) {
                            return applied;
                        }
                        return after_vrx_retuned(id, params);
                    }();
                    if (!moved && engine_.remove_vrx(id)) {
                        after_vrx_removed(id, "the trunk follower could not retune it");
                    }
                    break;
                }
                case engine::TrunkAction::Kind::Release: {
                    const engine::VrxId id{static_cast<std::uint32_t>(action.vrx)};
                    trunk_.voice_nodes.erase(action.vrx);
                    if (engine_.remove_vrx(id)) {
                        after_vrx_removed(id, "the trunk call it followed ended");
                    }
                    break;
                }
            }
        }
    }
}

void ServerImpl::drain_trunk() {
    if (trunk_.follower == nullptr || !trunk_.control) {
        return;
    }
    std::deque<DecodedMessage> batch;
    bool ended = false;
    {
        const std::scoped_lock held(trunk_.inbox->lock);
        batch.swap(trunk_.inbox->messages);
        ended = trunk_.inbox->control_ended;
    }
    if (ended) {
        trunk_.control_node.reset();
        trunk_stop("the control channel's decoder ended");
        return;
    }
    const double now = trunk_now();

    // The span follows the front end; a call outside it cannot be heard
    // without moving the front end off the control channel.
    const engine::EngineInfo info = engine_.info();
    if (info.source_rate == 0) {
        trunk_stop("the source closed");
        return;
    }
    const auto centre = static_cast<std::int64_t>(info.source_center);
    const auto half = static_cast<std::int64_t>(info.source_rate) / 2;
    const auto span = std::make_pair(centre - half, centre + half);
    // The front end moved so the control channel is outside the span: there
    // is nothing left to follow, whether or not the engine kept the receiver.
    if (trunk_.control_hz < span.first || trunk_.control_hz > span.second) {
        trunk_stop("the control channel is outside the span");
        return;
    }
    if (trunk_.span != span) {
        trunk_.span = span;
        trunk_.follower->set_span(span.first, span.second, now);
    }

    const auto integer = [](const DecodedMessage& m, std::string_view key)
        -> std::optional<std::int64_t> {
        const DecodedField* f = m.field(key);
        const std::int64_t* v = f == nullptr ? nullptr : f->integer();
        return v == nullptr ? std::nullopt : std::optional<std::int64_t>(*v);
    };
    const auto flag = [](const DecodedMessage& m, std::string_view key) {
        const DecodedField* f = m.field(key);
        const bool* v = f == nullptr ? nullptr : f->flag();
        return v != nullptr && *v;
    };

    for (const DecodedMessage& message : batch) {
        if (message.vrx == trunk_.control->value) {
            if (message.kind != "tsbk") {
                continue;
            }
            const DecodedField* octets = message.field("octets");
            const std::vector<std::uint8_t>* bytes = octets == nullptr ? nullptr : octets->bytes();
            if (bytes == nullptr || bytes->size() != decode::kP25TsbkOctets) {
                continue;
            }
            std::array<std::uint8_t, decode::kP25TsbkOctets> raw{};
            std::copy(bytes->begin(), bytes->end(), raw.begin());
            const decode::P25Tsbk tsbk = decode::p25_tsbk_from_octets(raw);
            if (!tsbk.crc_ok) {
                continue;
            }
            ++trunk_.tsbks;
            for (const decode::P25TrunkGrant& g : trunk_.reader.read(tsbk)) {
                if (!g.frequency_hz) {
                    continue;
                }
                ++trunk_.grants;
                engine::TrunkGrant grant;
                grant.talkgroup = g.group;
                grant.source = g.source;
                grant.frequency_hz = static_cast<std::int64_t>(*g.frequency_hz);
                grant.options_known = g.options_known;
                grant.encrypted = g.encrypted;
                grant.emergency = g.emergency;
                grant.initial = g.initial;
                trunk_.follower->grant(grant, now);
            }
            continue;
        }
        if (!trunk_.voice_nodes.contains(message.vrx)) {
            continue;
        }
        engine::TrunkVoice voice;
        if (message.kind == "tdu" || message.kind == "tdulc") {
            voice.terminator = true;
        } else if (message.kind == "hdu" || message.kind == "ldu1" || message.kind == "ldu2") {
            if (const auto tg = integer(message, "talkgroup"); tg) {
                voice.talkgroup = static_cast<std::uint32_t>(*tg);
            }
            if (const auto src = integer(message, "source"); src) {
                voice.source = static_cast<std::uint32_t>(*src);
            }
            // The header's and LDU2's flag come from the ALGID; LDU1's is the
            // Link Control's, which can be protected over clear voice, as
            // the retired p25trunk plugin found.
            voice.encrypted = message.kind != "ldu1" && flag(message, "encrypted");
        } else {
            continue;
        }
        trunk_.follower->voice(message.vrx, voice, now);
    }

    trunk_.follower->tick(now);
    trunk_apply();
}

void ServerImpl::write_trunk_status(schema::TrunkStatus::Builder out) const {
    out.setEnabled(trunk_.control.has_value());
    out.setControlVrx(trunk_.control ? trunk_.control->value : 0);
    out.setMaxFollowers(trunk_.max_followers);
    out.setTsbks(trunk_.tsbks);
    out.setGrants(trunk_.grants);
    out.setNote(kj::StringPtr(trunk_.note.c_str()));

    auto rules = out.initRules();
    auto allow = rules.initAllow(static_cast<unsigned>(trunk_.rules.allow.size()));
    unsigned i = 0;
    for (const std::uint32_t tg : trunk_.rules.allow) {
        allow.set(i++, tg);
    }
    auto deny = rules.initDeny(static_cast<unsigned>(trunk_.rules.deny.size()));
    i = 0;
    for (const std::uint32_t tg : trunk_.rules.deny) {
        deny.set(i++, tg);
    }
    auto prio = rules.initPriorities(static_cast<unsigned>(trunk_.rules.priority.size()));
    i = 0;
    for (const auto& [tg, p] : trunk_.rules.priority) {
        prio[i].setTalkgroup(tg);
        prio[i].setPriority(p);
        ++i;
    }

    // The follower's revision restarts with each run, so the generation
    // sits in the high bits.
    out.setRevision((trunk_.generation << 40) |
                    (trunk_.follower == nullptr ? 0 : trunk_.follower->revision()));
    if (trunk_.follower == nullptr) {
        return;
    }
    const auto wall = [this](double s) {
        return trunk_.epoch_wall_ns + static_cast<std::int64_t>(s * 1e9);
    };
    const std::vector<engine::TrunkCall> calls = trunk_.follower->calls();
    auto list = out.initCalls(static_cast<unsigned>(calls.size()));
    for (unsigned c = 0; c < list.size(); ++c) {
        const engine::TrunkCall& call = calls[c];
        auto row = list[c];
        row.setId(call.id);
        row.setTalkgroup(call.talkgroup);
        row.setHasSource(call.source.has_value());
        row.setSource(call.source.value_or(0));
        row.setFrequency(call.frequency_hz);
        row.setStartNs(wall(call.start_s));
        row.setEndNs(wall(call.end_s));
        row.setActive(call.active);
        row.setEncrypted(call.encrypted);
        row.setEmergency(call.emergency);
        row.setFollowed(call.followed);
        row.setVrx(call.vrx);
        row.setSkip(engine::trunk_skip_name(call.skip));
        row.setEndReason(kj::StringPtr(call.end_reason.c_str()));
        row.setPriority(call.priority);
    }
}

void ServerImpl::stop() {
    // A mutex rather than an exchanged flag, because the second caller has to
    // wait for the first to finish rather than race the destructor that
    // follows it.
    std::scoped_lock stopping(stop_lock_);
    if (stopped_) {
        return;
    }
    stopped_ = true;

    // Before anything else is taken down, so no plugin is mid-call into a
    // server that is half gone, and no command it sends on its way out
    // reaches the loop.
    stop_plugins();

    // First, and before the loop is told to end. A listing's result comes
    // back through a fulfiller that arms this loop, so the thread that can
    // fire one has to be joined while the loop is still there to be armed.
    close_listings();
    close_capture_jobs();

    // Taken off before the loop goes. Once this returns no call into
    // wake_loop is running or will start.
    engine_.set_retune_sink({});

    {
        std::scoped_lock held(sink_lock_);

        // Set under the lock that installs a sink, which is the whole point
        // of it. A subscribeSpectrum waiting here would otherwise put a fresh
        // sink on the engine after the removal below, and stop() is past this
        // section by then, so nothing would ever take the replacement off.
        sink_closed_ = true;

        if (sink_installed_) {
            // Asynchronous, so this does not stop delivery; it only stops the
            // engine reaching for the sink on dispatches recorded after it.
            // The gate below is what actually ends the calls.
            static_cast<void>(engine_.set_spectrum_sink({}));
            sink_installed_ = false;
        }

    }

    if (shutdown_.get() != nullptr) {
        shutdown_->fulfill();
    }
    if (loop_.joinable()) {
        loop_.join();
    }

    // The receivers the plugins opened, which nobody else will remove: a
    // plugin has no session whose ending would. The loop is joined, so its
    // maps are this thread's now, and the bookkeeping after_vrx_removed would
    // do is about to be dropped with the rest of the server.
    for (const PluginSlot& slot : plugins_) {
        for (const auto& [id, owner] : vrx_owners_) {
            if (owner.session == slot.session) {
                static_cast<void>(engine_.remove_vrx(engine::VrxId{id}));
            }
        }
    }

    // The sigid lane before the gate. On an unthrottled source a spectrum
    // sink call waits inside the gate for the lane to hand a slot back, and a
    // lane told to stop wakes that wait and lets the call return, so the gate
    // below is not left waiting on a lane that has stopped consuming.
    stop_sigid();

    // Only now, with the loop joined, can this wait for a sink call that is
    // already running: a sink call blocked on the loop thread would deadlock
    // against a stop() that had not yet released it. After this the callable
    // is inert whether or not the engine still holds it.
    {
        std::scoped_lock owned(gate_->lock);
        gate_->owner = nullptr;
    }
    // Every receiver this server was watching, taken off only now: the map
    // is loop-thread state and the loop has just been joined, so this is the
    // first moment it can be read from here. sink_closed_ above is what
    // stopped a subscribePassband adding to it in the meantime.
    for (const auto& entry : passband_sinks_) {
        static_cast<void>(engine_.set_passband_sink(engine::VrxId{entry.first}, {}));
    }
    passband_sinks_.clear();
    passband_nodes_.clear();

    // Every signal decoder: the taps first, then the audio routes below let go
    // of theirs, then each plugin is waited for.
    for (auto& [vrx, slot] : signal_slots_) {
        if (slot.tap != 0) {
            static_cast<void>(engine_.detach_wideband_tap(slot.tap));
        }
        slot.run->request_stop();
    }

    // The same, for every receiver this server was carrying audio from. Each
    // route's owner is cleared under its own lock, which is what makes a
    // sink call already inside on_audio_chunk finish before this returns.
    for (const auto& entry : audio_routes_) {
        static_cast<void>(
            engine_.detach_audio_sink(engine::VrxId{entry.first}, entry.second->sink));
        const std::scoped_lock owned(entry.second->lock);
        entry.second->owner = nullptr;
        entry.second->nodes.clear();
        entry.second->tap = nullptr;
        entry.second->tap_work = nullptr;
        entry.second->tap_lane = nullptr;
        entry.second->signal = nullptr;
    }
    audio_routes_.clear();
    signal_slots_.clear();
    signal_retiring_.clear();

    // Every tap inert, under its own lock, so a chunk already being segmented
    // on a lane finishes before this returns and a later one finds null.
    for (const auto& entry : transcript_taps_) {
        const std::scoped_lock owned(entry.second->lock);
        entry.second->owner = nullptr;
    }
    transcript_taps_.clear();

    // And every RDS decoder, on the same terms. Taking each route's lock is
    // what makes a sink call already inside the decoder finish before this
    // returns; there is no owner to clear, because the decode reaches
    // nothing outside its own route.
    for (const auto& entry : rds_routes_) {
        static_cast<void>(
            engine_.detach_audio_sink(engine::VrxId{entry.first}, entry.second->sink));
        const std::scoped_lock owned(entry.second->lock);
    }
    rds_routes_.clear();

    // And every event decoder. Clearing owner under the route's lock is what
    // makes a sink call already inside on_decoded_chunk finish before this
    // returns, and what makes a later one ring nothing.
    for (const auto& entry : decode_fanouts_) {
        static_cast<void>(
            engine_.detach_audio_sink(engine::VrxId{entry.first.first}, entry.second->sink));
        entry.second->clear();
    }
    decode_fanouts_.clear();
    for (const auto& entry : decode_routes_) {
        entry.second->fanout = nullptr;
        const std::scoped_lock owned(entry.second->lock);
        entry.second->owner = nullptr;
        entry.second->nodes.clear();
    }
    decode_routes_.clear();

    // The decode lanes last of the sample-side work: every route above has
    // its owner cleared, so a job still queued finds nothing to reach, and a
    // sink called after this finds a lane that refuses the chunk. Each is
    // shared with its sink callables and outlives this server in them when
    // it has to; stopped here, it holds no thread.
    for (const auto& lane : lanes_) {
        lane->stop();
    }
    for (const auto& lane : event_lanes_) {
        lane->stop();
    }

    // The recogniser after every tap is inert and every lane stopped, so
    // nothing can submit to it while it goes. Its destructor cancels a
    // download or a load in progress and waits for an utterance being
    // recognised, a second or so at worst. What it sends on the way out goes
    // to transcript_pending_, which nothing reads now.
    transcriber_.reset();
    transcript_nodes_.clear();

    {
        std::scoped_lock held(frame_lock_);
        pending_.reset();
        spare_.clear();
        passband_pending_.clear();
        passband_spare_.clear();
    }

    // Released here rather than left to the destructor, for the same reason
    // the frame buffers are: the detector holds several arrays of one double
    // per bin, and a Server kept alive after stop() should not be holding a
    // frame's worth of them. Safe only now, with the sigid lane joined and
    // the loop joined, because those are the two threads that could be
    // inside it.
    //
    // WHAT THE LAST SENTENCE USED TO SAY: "with the gate closed and the loop
    // joined". The gate closes off the completion thread, which no longer
    // runs the detector.
    {
        std::scoped_lock held(detect_lock_);
        detecting_.store(false, std::memory_order_relaxed);
        // The engine's run() has ended or is ending, and it leaves the last
        // segment open until close_capture, so these still land.
        if (annotator_.has_value()) {
            annotator_->finish();
        }
        detector_.reset();
        annotator_.reset();
        tier_two_.reset();
        tier_two_decision_ = 0;
        front_end_.reset();
        have_front_end_decision_ = false;
        last_front_end_decision_ = 0;
        withdraw_detections_locked();
    }
    finish_decoded_annotations();

    release_engine(engine_);
}

}  // namespace

Expected<std::unique_ptr<Server>> Server::create(engine::Engine& engine,
                                                 const ServerOptions& options) {
    // Before the engine is claimed and before a port is bound, so a caller
    // that got this wrong has no half-built server to tidy up.
    //
    // There is no unauthenticated path and this is what makes that true. An
    // empty token meaning "serve anybody" would be a one-line convenience
    // that ships an engine the whole machine can drive, out of code that
    // reads as configured. See ServerOptions::token.
    if (options.token.empty()) {
        return fail(std::format(
            "the RPC server was given no token, and there is no unauthenticated mode. Put {} "
            "bytes in ServerOptions::token; core/rpc/token.h mints and loads a file holding "
            "them",
            kTokenBytes));
    }
    if (options.token.size() != kTokenBytes) {
        return fail(std::format(
            "the RPC server was given a {}-byte token and it has to be exactly {}",
            options.token.size(), kTokenBytes));
    }

    if (auto claim = claim_engine(engine); !claim) {
        return std::unexpected(claim.error());
    }

    // The claim is released by ~ServerImpl through stop(), including on the
    // failure below, so a bind that lost a race to another process does not
    // leave the engine looking taken.
    auto server = std::make_unique<ServerImpl>(engine);
    if (auto started = server->start(options); !started) {
        return std::unexpected(started.error());
    }

    // Installed here and not lazily, because server.h says the server owns one
    // sink for its whole life and fans out from it. A refusal is kept rather
    // than fatal: an engine with no spectrum stage, or one whose source is not
    // open yet, still serves info, the receivers and the counters, and
    // subscribeSpectrum retries the install and reports the engine's reason if
    // it still cannot.
    static_cast<void>(server->ensure_sink());

    return std::unique_ptr<Server>(std::move(server));
}

}  // namespace revenant::rpc
