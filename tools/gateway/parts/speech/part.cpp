#include "tools/gateway/parts/speech/part.h"

#include <algorithm>
#include <deque>
#include <map>
#include <mutex>
#include <utility>

#include "models/adopted_receivers.h"
#include "models/transcription.h"
#include "tools/gateway/parts/speech/transcripts.h"
#include "tools/gateway/parts/voice/aliases.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kKeptOn = "speech:on";
constexpr std::string_view kStatus = "transcriptionStatus";
constexpr auto kPoll = 1s;
// While the model is on its way and somebody watches its progress.
constexpr auto kBusyPoll = 500ms;
// A transcript is seconds of speech, so this many waiting is a lane that has
// stood still for a long time.
constexpr std::size_t kMostWaiting = 64;
constexpr std::chrono::milliseconds kGoneMemory{ui::kAdoptedMemoryMs};

[[nodiscard]] std::optional<Refusal> check_choice(const Command& c)
{
    const auto choice = c.get_string("choice");
    return choice && ui::transcribe_choice_from_name(*choice)
               ? std::nullopt
               : std::optional(bad("choice must be auto, on or off."));
}

constexpr Argument kSwitch[] = {kOn};
constexpr Argument kChoice[] = {kVrx, {"choice", Kind::Text, true, 0.0, 4.0}};
constexpr Operation kOperations[] = {
    {.op = "setTranscription", .arguments = kSwitch, .slow = true},
    {.op = "setVrxTranscribe", .arguments = kChoice, .check = check_choice},
};

[[nodiscard]] std::int64_t unix_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

// What the engine's thread leaves for the lane. One for each subscription, so
// that what an earlier one still brings is told apart.
struct Inbox {
    std::mutex mutex;
    std::deque<rpc::Transcript> waiting;
    std::optional<std::string> ended;
    bool woken = false;

    // Whether the lane has to be told.
    [[nodiscard]] bool put(const rpc::Transcript& transcript)
    {
        const std::lock_guard lock(mutex);
        waiting.push_back(transcript);
        if (waiting.size() > kMostWaiting) {
            // The next one says how many are missing before it.
            const std::uint64_t lost = waiting.front().dropped_before + 1;
            waiting.pop_front();
            waiting.front().dropped_before += lost;
        }
        return !std::exchange(woken, true);
    }
    [[nodiscard]] bool end(const std::string& reason)
    {
        const std::lock_guard lock(mutex);
        ended = reason.empty() ? "no reason given" : reason;
        return !std::exchange(woken, true);
    }
};

class Speech final : public Part {
public:
    std::string_view name() const override { return "speech"; }
    std::span<const Operation> operations() const override { return kOperations; }

    Answer<Outcome> run(const Command& c, Bench& bench) override
    {
        if (c.op != "setVrxTranscribe") {
            return refuse(code::kUnknownOp, "This gateway does not know that command.");
        }
        const auto vrx = static_cast<std::uint32_t>(c.get_u64("vrx").value_or(0));
        const auto choice = ui::transcribe_choice_from_name(c.get_string("choice").value_or(""));
        const auto placed = bench.receiver(vrx);
        if (!placed || !choice) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        const std::uint64_t engine = placed->engine;
        const rpc::TranscribeChoice before = placed->receiver->transcribe;
        if (const auto set = bench.client()->set_vrx_transcribe(engine, *choice); !set) {
            return std::unexpected(engine_refusal(set.error()));
        }
        choices_.try_emplace(vrx, Choice{.found = before}).first->second.now = *choice;
        sent_.note({engine, *choice});
        bench.refresh(vrx);
        const auto after = bench.receiver(vrx);
        if (!after) {
            return refuse(code::kGone, "That receiver is gone.");
        }
        return Outcome{.receiver = *after->receiver};
    }

    Answer<Job> begin(const Command& c, Bench& bench) override
    {
        if (c.op != "setTranscription") {
            return refuse(code::kUnknownOp, "This gateway does not know that command.");
        }
        const bool on = c.get_bool("on").value_or(false);
        about_to_switch(bench);
        // Written by the one and read by the other, which comes after it.
        const auto status = std::make_shared<rpc::TranscriptionStatus>();
        return Job{
            .work = [on, status](rpc::Client& client) -> Answer<std::string> {
                auto set = client.set_transcription(on);
                if (!set) {
                    return std::unexpected(engine_refusal(set.error()));
                }
                *status = std::move(*set);
                return "{}";
            },
            .after = [this, on, status](Answer<std::string> done,
                                        Bench& b) -> Answer<Outcome> {
                next_poll_ = {};
                if (!done) {
                    return std::unexpected(done.error());
                }
                wanted_ = on;
                // The engine has done it. A disk that refuses costs only the
                // memory of it in the next session.
                static_cast<void>(b.keep(kKeptOn, on ? "true" : "false"));
                switched(*status);
                subscribe(b);
                tell(b);
                return Outcome{.json = transcription_fields(status_, fault()).str()};
            }};
    }

    void started(Bench& bench) override
    {
        next_poll_ = {};
        note_receivers(bench);
        read_status(bench);
        if (!wanted_) {
            if (const auto kept = bench.kept(kKeptOn)) {
                wanted_ = *kept == "true";
            } else {
                // Nothing when the desktop has never set it either: the engine is
                // then left as it is.
                wanted_ = webgate::read_desktop_settings(bench.desktop().settings).transcribe;
            }
        }
        switch_due_ = wanted_.has_value();
        try_switch(bench);
        // On or off: another program may turn it on.
        subscribe(bench);
        send_choices(bench);
        tell(bench);
    }

    void leaving(Bench& bench) override
    {
        rpc::Client& client = *bench.client();
        client.unsubscribe_transcripts();
        inbox_.reset();
        if (touched_ && found_on_) {
            static_cast<void>(client.set_transcription(*found_on_));
        }
        // The client's own receivers go with it; the rest stay.
        for (const auto& [vrx, choice] : choices_) {
            const auto placed = bench.receiver(vrx);
            if (placed && placed->receiver->opened_by != "client" && choice.now != choice.found) {
                static_cast<void>(client.set_vrx_transcribe(placed->engine, choice.found));
            }
        }
    }

    void stopped() override
    {
        inbox_.reset();
        sent_.forget();
        known_.clear();
        status_ = {};
        status_read_ = unsupported_ = switch_due_ = false;
        switch_fault_.clear();
        stream_fault_.clear();
        poll_fault_.clear();
    }

    void reset() override
    {
        wanted_.reset();
        found_on_.reset();
        touched_ = false;
        choices_.clear();
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (unsupported_ || now < next_poll_) {
            return;
        }
        read_status(bench);
        try_switch(bench);
        if (inbox_ == nullptr && stream_fault_.empty()) {
            subscribe(bench);
        }
        send_choices(bench);
        tell(bench);
        using State = rpc::TranscriptionModelState;
        const State state = status_.model_state;
        const bool busy = state == State::Downloading || state == State::Verifying ||
                          state == State::Loading ||
                          (state == State::Absent && status_.enabled);
        next_poll_ = now + (busy ? std::chrono::milliseconds(kBusyPoll) : kPoll);
    }

    void receivers_changed(Bench& bench) override
    {
        note_receivers(bench);
        if (!unsupported_) {
            send_choices(bench);
        }
    }

    void receiver_gone(Bench& bench, std::uint32_t vrx, std::string_view) override
    {
        choices_.erase(vrx);
        note_receivers(bench);
    }

private:
    struct Choice {
        rpc::TranscribeChoice now = rpc::TranscribeChoice::Auto;
        rpc::TranscribeChoice found = rpc::TranscribeChoice::Auto;
    };
    struct Known {
        std::uint32_t vrx = 0;
        bool replay = false;
        std::optional<Clock::time_point> gone;
    };

    // ---- The switch

    // What the engine was set to is read before the first change of it.
    void about_to_switch(Bench& bench)
    {
        if (!touched_ && !found_on_) {
            read_status(bench);
        }
        touched_ = true;
    }

    void read_status(Bench& bench)
    {
        auto status = bench.client()->transcription_status();
        if (status) {
            take(std::move(*status));
            poll_fault_.clear();
            if (!touched_ && !found_on_) {
                found_on_ = status_.enabled;
            }
        } else if (!refused_for_good(status.error()) && !rpc::timed_out(status.error())) {
            poll_fault_ = engine_sentence(status.error());
        }
    }

    void take(rpc::TranscriptionStatus status)
    {
        status_ = std::move(status);
        status_.detail = engine_sentence(status_.detail, "The transcription does not work now.");
        status_read_ = true;
    }

    void switched(const rpc::TranscriptionStatus& status)
    {
        take(status);
        switch_due_ = unsupported_ = false;
        switch_fault_.clear();
        stream_fault_.clear();
        poll_fault_.clear();
    }

    // To what is wanted, after a new start of the engine or the client.
    void try_switch(Bench& bench)
    {
        if (!switch_due_ || unsupported_) {
            return;
        }
        if (status_read_ && status_.enabled == *wanted_) {
            switch_due_ = false;
            return;
        }
        about_to_switch(bench);
        const auto set = bench.client()->set_transcription(*wanted_);
        if (set) {
            switched(*set);
        } else if (!refused_for_good(set.error()) && !rpc::timed_out(set.error())) {
            // Not asked again before the client does: the answer would be the same.
            switch_due_ = false;
            switch_fault_ = engine_sentence(set.error());
        }
    }

    // An engine from before speech to text. That is no failure to try again.
    [[nodiscard]] bool refused_for_good(const Error& error)
    {
        if (error.category != ErrorCategory::Unimplemented) {
            return false;
        }
        unsupported_ = true;
        return true;
    }

    [[nodiscard]] std::string fault() const
    {
        if (unsupported_) {
            return "This engine does not transcribe.";
        }
        if (!switch_fault_.empty()) {
            return switch_fault_;
        }
        if (!stream_fault_.empty()) {
            return stream_fault_;
        }
        return poll_fault_;
    }

    void tell(Bench& bench)
    {
        bench.tell(kStatus, transcription_status_event(status_, fault()));
    }

    // ---- Each receiver's choice

    // A receiver whose mode changed, and every one after an engine restart, is
    // another to the engine, which knows nothing of the choice.
    void send_choices(Bench& bench)
    {
        std::vector<ui::VrxTranscribeWant> wants;
        for (const auto& [vrx, choice] : choices_) {
            if (const auto placed = bench.receiver(vrx)) {
                wants.push_back({placed->engine, choice.now});
            }
        }
        sent_.prune(wants);
        for (const ui::VrxTranscribeWant& want : sent_.plan(wants)) {
            const auto vrx = bench.vrx_of(want.vrx);
            const auto placed = vrx ? bench.receiver(*vrx) : std::nullopt;
            if (!placed) {
                continue;
            }
            if (placed->receiver->transcribe == want.choice) {
                sent_.note(want);
                continue;
            }
            const auto set = bench.client()->set_vrx_transcribe(want.vrx, want.choice);
            if (!set && rpc::timed_out(set.error())) {
                return;  // the next tick goes on
            }
            sent_.note(want);
            if (set) {
                bench.refresh(*vrx);
            }
        }
    }

    // ---- Transcripts

    void subscribe(Bench& bench)
    {
        if (inbox_ != nullptr || unsupported_) {
            return;
        }
        auto inbox = std::make_shared<Inbox>();
        const auto wake = [this, &bench, inbox, later = bench.later()] {
            later([this, &bench, inbox] { drain(bench, inbox); });
        };
        const auto done = bench.client()->subscribe_transcripts(
            [inbox, wake](const rpc::Transcript& transcript) {
                if (inbox->put(transcript)) {
                    wake();
                }
            },
            [inbox, wake](const std::string& reason) {
                if (inbox->end(reason)) {
                    wake();
                }
            });
        if (done) {
            inbox_ = std::move(inbox);
        } else if (!refused_for_good(done.error()) && !rpc::timed_out(done.error())) {
            stream_fault_ = engine_sentence(done.error());
        }
    }

    void drain(Bench& bench, const std::shared_ptr<Inbox>& inbox)
    {
        if (inbox != inbox_) {
            return;
        }
        std::deque<rpc::Transcript> arrived;
        std::optional<std::string> ended;
        {
            const std::lock_guard lock(inbox->mutex);
            arrived.swap(inbox->waiting);
            ended = std::exchange(inbox->ended, std::nullopt);
            inbox->woken = false;
        }
        if (!arrived.empty()) {
            say_all(bench, arrived);
        }
        if (ended) {
            // Asked for again when the client turns the switch, and not before: an
            // engine that ended it once would end the next for the same reason.
            inbox_.reset();
            stream_fault_ = engine_sentence(*ended, "The engine ended the transcripts.");
            tell(bench);
        }
    }

    void say_all(Bench& bench, const std::deque<rpc::Transcript>& arrived)
    {
        // The two together, since one is told by the other.
        const auto stats = bench.client()->source_stats();
        const std::int64_t now = unix_ns();
        const auto source = stats ? std::optional(SourceNow{stats->write_index,
                                                            bench.radio().rate_hz})
                                  : std::nullopt;
        std::optional<rpc::TimeShiftExtent> replay;
        for (const rpc::Transcript& t : arrived) {
            // The recogniser answers a second or two after the speech, when the
            // receiver of a followed call has usually gone.
            const auto it = known_.find(t.vrx);
            const bool past = it != known_.end() && it->second.replay;
            if (past && !replay) {
                replay = bench.client()->timeshift({}).value_or(rpc::TimeShiftExtent{});
            }
            const SpokenAt at = past && replay->replaying
                                    ? spoken_in_replay(t, replay->replay_ns, replay->replay_speed)
                                : past ? spoken_at(t, now, {})
                                       : spoken_at(t, now, source);
            const std::uint32_t vrx = bench.vrx_of(t.vrx).value_or(
                it == known_.end() ? 0 : it->second.vrx);
            bench.say(transcript_event(vrx, t, at, alias_for(bench, t)));
            bench.pass_transcript(t);
        }
    }

    [[nodiscard]] static std::optional<std::string> alias_for(const Bench& bench,
                                                              const rpc::Transcript& t)
    {
        const auto talkgroup = talkgroup_of(t);
        return talkgroup ? alias_of(bench, system_of(t), *talkgroup) : std::nullopt;
    }

    void note_receivers(Bench& bench)
    {
        const auto now = Clock::now();
        std::map<std::uint64_t, Known> there;
        for (const Bench::Placed& p : bench.all()) {
            there[p.engine] = {p.receiver->vrx, p.receiver->params.timeshift_replay, {}};
        }
        for (const auto& [engine, known] : known_) {
            const auto gone = known.gone.value_or(now);
            if (now - gone <= kGoneMemory) {
                there.try_emplace(engine, Known{known.vrx, known.replay, gone});
            }
        }
        known_ = std::move(there);
    }

    // What the client chose, or else the desktop. Nothing: neither did.
    std::optional<bool> wanted_;
    // The switch as it was before this client, and whether it has been moved.
    std::optional<bool> found_on_;
    bool touched_ = false;
    std::map<std::uint32_t, Choice> choices_;  // by vrx

    // Of this engine only.
    rpc::TranscriptionStatus status_;
    bool status_read_ = false;
    ui::VrxTranscribeSent sent_;
    std::map<std::uint64_t, Known> known_;  // by the engine's number
    std::shared_ptr<Inbox> inbox_;          // null: not subscribed
    bool switch_due_ = false;
    bool unsupported_ = false;
    std::string switch_fault_;
    std::string stream_fault_;
    std::string poll_fault_;
    Clock::time_point next_poll_{};
};

}  // namespace

std::span<const Operation> speech_operations() { return kOperations; }

std::unique_ptr<Part> make_speech() { return std::make_unique<Speech>(); }

}  // namespace revenant::gateway
