#include "tests/gateway/support/cases.h"
#include "tools/gateway/parts/speech/transcripts.h"

namespace revenant::gateway::fixtures {

void add_speech(Cases& cases)
{
    rpc::TranscriptionStatus ready;
    ready.enabled = true;
    ready.model_state = rpc::TranscriptionModelState::Ready;
    ready.model_name = "large-v3-turbo";
    ready.queued = 1;
    ready.rejected = 4;
    ready.last_latency_ms = 1'240.0;

    rpc::TranscriptionStatus downloading;
    downloading.enabled = true;
    downloading.model_state = rpc::TranscriptionModelState::Downloading;
    downloading.model_name = "large-v3-turbo";
    downloading.bytes_done = 690'000'000;
    downloading.bytes_total = 1'500'000'000;

    cases.valid("setTranscription", R"({"on":true})", transcription_fields(downloading, {}).str());
    cases.invalid("setTranscription without on", "setTranscription", "{}");
    cases.invalid("setTranscription with a number", "setTranscription", R"({"on":1})");

    Receiver chosen = example_receiver();
    chosen.transcribe = rpc::TranscribeChoice::On;
    cases.valid("setVrxTranscribe", R"({"vrx":3,"choice":"on"})", receiver_fields(chosen).str());
    cases.invalid("setVrxTranscribe with no such choice", "setVrxTranscribe",
                  R"({"vrx":3,"choice":"yes"})");
    cases.invalid("setVrxTranscribe without a receiver", "setVrxTranscribe", R"({"choice":"on"})");

    cases.event("transcriptionStatus ready", transcription_status_event(ready, {}));
    cases.event("transcriptionStatus downloading", transcription_status_event(downloading, {}));
    // Before the size is known.
    downloading.bytes_done = downloading.bytes_total = 0;
    cases.event("transcriptionStatus downloading without downloadFraction",
                transcription_status_event(downloading, {}));
    rpc::TranscriptionStatus failed;
    failed.enabled = true;
    failed.model_state = rpc::TranscriptionModelState::Failed;
    failed.model_name = "large-v3-turbo";
    failed.detail = "The transcription does not work now. The gateway's log says why.";
    cases.event("transcriptionStatus failed", transcription_status_event(failed, {}));

    rpc::Transcript said;
    said.sequence = 17;
    said.center_hz = 100'250'000;
    said.low_hz = 100'243'750;
    said.high_hz = 100'256'250;
    said.mode = "nfm";
    said.text = "Station two, go ahead.";
    said.confidence = 0.87F;
    said.no_speech_prob = 0.03F;
    const SpokenAt at{kNoonNs - 4'000'000'000, kNoonNs - 1'500'000'000};
    // Each field that may be absent is in one of these and missing in another.
    cases.event("transcript", transcript_event(3, said, at, {}));
    cases.event("transcript without vrx", transcript_event(0, said, at, {}));

    said.sequence = 18;
    said.dropped_before = 1;
    said.mode = "p25p1";
    said.fields = {{"nac", std::int64_t{0x293}}};
    cases.event("transcript with fields and no talkgroup", transcript_event(3, said, at, {}));
    said.fields = {{"nac", std::int64_t{0x293}},
                   {"talkgroup", std::int64_t{1201}},
                   {"source", std::int64_t{4660}}};
    cases.event("transcript with a talkgroup and no alias", transcript_event(3, said, at, {}));
    cases.event("transcript with an alias", transcript_event(3, said, at, "Example Dispatch"));
    cases.event("transcript with an alias, without vrx",
                transcript_event(0, said, at, "Example Dispatch"));
}

}  // namespace revenant::gateway::fixtures
