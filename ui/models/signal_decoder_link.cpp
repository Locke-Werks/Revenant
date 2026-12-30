// EngineLink's signal decoder half: the plugins the engine loaded, the switch
// and the program for each receiver, and what the pane's decoder says.
//
// Split out the way transcribe_link.cpp is, and shaped like it: the switch is
// kept against the rack entry and reconciled, so a receiver this client
// removes and adds again gets its decoder back. models/signal_decoder.h holds
// the rules, with cases in ui/tests/test_signal_decoder.cpp.
//
// THE TWO THREADS, FOR THIS FILE SPECIFICALLY
//
//   The SUPERVISOR owns the Client, so it alone calls signal_decoders,
//   set_signal_decoder, select_signal_program and signal_decoder_status.
//   poll_signal_decoders, apply_signal_decoders, forget_signal_decoders and
//   note_signal_decoders are its, and signal_runs_ with them.
//
//   The QT thread runs the setters, the two adopts and every getter, and owns
//   the choices.
//
// AN ENGINE THAT REFUSES THE LIST HAS NO DECODERS, and that is all: one built
// before the call answers every one of the four that way, so nothing is said,
// nothing more is asked on that connection, and no control is drawn.

#include "models/engine_link.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <QMetaObject>

#include "models/signal_decoder.h"

namespace revenant::ui {
namespace {

// The schema's own limit: twice a second at the most.
constexpr std::chrono::milliseconds kSignalDecoderPoll{500};

// A failure of the connection and not an answer about the decoder. The next
// pass asks again, or the liveness probe finds the engine gone.
[[nodiscard]] bool no_answer(const Error& failure)
{
    return failure.category == ErrorCategory::Unreachable ||
           failure.category == ErrorCategory::Disconnected ||
           failure.category == ErrorCategory::TimedOut;
}

}  // namespace

// ---------------------------------------------------------------------------
// The Qt thread: the list
// ---------------------------------------------------------------------------

void EngineLink::adopt_signal_plugins()
{
    {
        const std::lock_guard<std::mutex> lock(decoded_mutex_);
        if (!has_signal_plugins_handover_) {
            return;
        }
        has_signal_plugins_handover_ = false;
        signal_plugins_ = std::move(handover_signal_plugins_);
        handover_signal_plugins_ = {};
    }
    emit signalDecoderPluginsChanged();
    refresh_signal_decoders();
}

QString EngineLink::signalDecoderPluginStatus() const
{
    // Empty without a scan, which a refusal also reads as.
    if (!connected_ || !signal_plugins_.scanned) {
        return {};
    }
    return QString::fromStdString(signal_plugins_.status);
}

QVariantList EngineLink::signalDecoderPluginFiles() const
{
    QVariantList out;
    if (!connected_ || !signal_plugins_.scanned) {
        return out;
    }
    for (const rpc::SignalDecoderFile& file : signal_plugins_.files) {
        QStringList modes;
        for (const std::string& mode : file.modes) {
            modes.append(QString::fromStdString(mode));
        }
        out.append(QVariantMap{
            {QStringLiteral("file"), QString::fromStdString(file.file)},
            {QStringLiteral("name"), QString::fromStdString(file.name)},
            {QStringLiteral("version"), QString::fromStdString(file.version)},
            {QStringLiteral("loaded"), file.loaded},
            {QStringLiteral("refusal"), QString::fromStdString(file.refusal)},
            {QStringLiteral("detail"), QString::fromStdString(file.detail)},
            {QStringLiteral("serves"), modes.isEmpty()
                                           ? QStringLiteral("serves no mode")
                                           : QStringLiteral("serves ") +
                                                 modes.join(QStringLiteral(", "))},
        });
    }
    return out;
}

int EngineLink::signalDecoderPluginCount() const
{
    return connected_ && signal_plugins_.scanned ? signal_decoder_count(signal_plugins_) : 0;
}

// ---------------------------------------------------------------------------
// The Qt thread: the pane's receiver
// ---------------------------------------------------------------------------

QVariantList EngineLink::signalDecoderPrograms() const
{
    QVariantList out;
    for (const rpc::SignalDecoderProgram& program : signal_view_.programs) {
        out.append(QVariantMap{
            {QStringLiteral("id"), program.id},
            {QStringLiteral("name"), QString::fromStdString(program.name)},
        });
    }
    return out;
}

SignalDecoderChoice* EngineLink::signal_choice(std::uint64_t key)
{
    const auto it = std::find_if(signal_choices_.begin(), signal_choices_.end(),
                                 [key](const SignalDecoderChoice& one) { return one.key == key; });
    return it == signal_choices_.end() ? nullptr : &*it;
}

void EngineLink::setSignalDecoderOn(bool on)
{
    if (pane_key_ == 0 || on == signal_view_.on || (on && !signal_view_.available)) {
        return;
    }
    SignalDecoderChoice* choice = signal_choice(pane_key_);
    if (choice == nullptr) {
        SignalDecoderChoice fresh;
        fresh.key = pane_key_;
        signal_choices_.push_back(std::move(fresh));
        choice = &signal_choices_.back();
    }
    choice->on = on;
    choice->serial = ++signal_serial_;
    choice->program.reset();
    choice->fault.clear();
    refresh_signal_decoders();
}

void EngineLink::selectSignalProgram(quint32 program)
{
    SignalDecoderChoice* choice = signal_choice(pane_key_);
    if (choice == nullptr || !choice->on) {
        return;
    }
    choice->program = program;
    choice->program_serial = ++signal_serial_;
    refresh_signal_decoders();
}

void EngineLink::refresh_signal_decoders()
{
    // A choice goes with its receiver, on post_transcribe_wants' rule.
    std::erase_if(signal_choices_, [this](const SignalDecoderChoice& one) {
        return rack_.find(one.key) == nullptr;
    });

    SignalDecoderReceiver pane;
    pane.key = pane_key_;
    pane.demod = wanted_.demod;
    pane.timeshift = receiver_status_.params.timeshift_replay;

    // A held receiver on the replay is not known as one here; the supervisor
    // has the engine's own params for it and starts nothing there.
    std::vector<SignalDecoderReceiver> receivers;
    if (!signal_choices_.empty()) {
        for (const RackEntry& entry : rack_.entries()) {
            if (entry.key == pane_key_) {
                receivers.push_back(pane);
            } else if (const HeldView* held = held_view(entry.key); held != nullptr) {
                SignalDecoderReceiver other;
                other.key = entry.key;
                other.demod = held->params.demod;
                receivers.push_back(other);
            }
        }
    }

    // Compared first, because this hangs off rackChanged, which fires on every
    // level the meters read.
    std::vector<SignalDecoderWant> wants =
        signal_decoder_wants(signal_choices_, receivers, signal_plugins_);
    if (wants != posted_signal_wants_) {
        posted_signal_wants_ = wants;
        {
            const std::lock_guard<std::mutex> lock(decoded_mutex_);
            requested_signal_wants_ = std::move(wants);
        }
        {
            const std::lock_guard<std::mutex> lock(supervisor_mutex_);
            decode_work_pending_ = true;
        }
        supervisor_wake_.notify_all();
    }

    std::string name;
    if (connected_ && receiver_id_ != 0 && pane_key_ != 0) {
        name = signal_decoder_offered(signal_plugins_, pane);
    }
    const SignalDecoderChoice* choice = signal_choice(pane_key_);
    SignalDecoderView next = signal_decoder_view(
        std::move(name), choice,
        choice == nullptr ? nullptr : signal_decoder_report_for(signal_reports_, *choice));
    if (next == signal_view_) {
        return;
    }
    const bool programs_moved = next.programs != signal_view_.programs;
    signal_view_ = std::move(next);

    // The list on a signal of its own: a drop-down handed a new model closes
    // its menu, and the other lines move while it is open.
    if (programs_moved) {
        emit signalDecoderProgramsChanged();
    }
    emit signalDecoderChanged();
}

void EngineLink::adopt_signal_decoders()
{
    {
        const std::lock_guard<std::mutex> lock(decoded_mutex_);
        if (!has_signal_reports_handover_) {
            return;
        }
        has_signal_reports_handover_ = false;
        signal_reports_ = std::move(handover_signal_reports_);
        handover_signal_reports_.clear();
    }
    for (SignalDecoderChoice& choice : signal_choices_) {
        if (const SignalDecoderReport* report = signal_decoder_report_for(signal_reports_, choice);
            report != nullptr) {
            signal_decoder_settle(choice, *report);
        }
    }
    refresh_signal_decoders();
}

// ---------------------------------------------------------------------------
// The supervisor thread
// ---------------------------------------------------------------------------

void EngineLink::poll_signal_decoders()
{
    // Once per connection, for the reason poll_vocoder_plugins gives.
    if (client_ == nullptr || signal_plugins_asked_) {
        return;
    }
    signal_plugins_asked_ = true;

    auto listed = client_->signal_decoders();
    signal_decoders_served_ = listed.has_value();
    {
        const std::lock_guard<std::mutex> lock(decoded_mutex_);
        handover_signal_plugins_ = listed ? std::move(*listed) : rpc::SignalDecoderPlugins{};
        has_signal_plugins_handover_ = true;
    }
    QMetaObject::invokeMethod(this, [this] { adopt_signal_plugins(); }, Qt::QueuedConnection);
}

SignalDecoderLive EngineLink::signal_live(std::uint64_t key) const
{
    SignalDecoderLive out;
    out.vrx = id_for_key(key, &out.demod);
    if (key != 0 && key == live_pane_key_) {
        out.center = live_receiver_params_.center;
        out.timeshift = timeshift_pane_on_replay_;
        return out;
    }
    for (const HeldVrx& held : held_) {
        if (held.key == key) {
            out.center = held.params.center;
            out.timeshift = held.params.timeshift_replay;
        }
    }
    return out;
}

void EngineLink::apply_signal_decoders()
{
    if (client_ == nullptr || !signal_decoders_served_) {
        return;
    }
    std::vector<SignalDecoderWant> wants;
    {
        const std::lock_guard<std::mutex> lock(decoded_mutex_);
        wants = requested_signal_wants_;
    }
    if (wants.empty() && signal_runs_.empty()) {
        return;
    }

    // Off first. Only where the receiver it was started on is still there: a
    // receiver that went took its decoder with it.
    std::erase_if(signal_runs_, [this, &wants](const SignalDecoderRun& run) {
        if (std::any_of(wants.begin(), wants.end(), [&run](const SignalDecoderWant& want) {
                return want.key == run.key;
            })) {
            return false;
        }
        if (run.vrx != 0 && !run.ended && signal_live(run.key).vrx == run.vrx) {
            static_cast<void>(client_->set_signal_decoder(run.vrx, false, std::string{}));
        }
        return true;
    });

    const auto now = std::chrono::steady_clock::now();
    const bool due = now - signal_polled_at_ >= kSignalDecoderPoll;
    if (due) {
        signal_polled_at_ = now;
    }

    for (const SignalDecoderWant& want : wants) {
        auto it = std::find_if(signal_runs_.begin(), signal_runs_.end(),
                               [&want](const SignalDecoderRun& one) { return one.key == want.key; });
        if (it == signal_runs_.end()) {
            SignalDecoderRun fresh;
            fresh.key = want.key;
            fresh.serial = want.serial;
            it = signal_runs_.insert(signal_runs_.end(), std::move(fresh));
        }
        SignalDecoderRun& run = *it;
        const SignalDecoderLive live = signal_live(want.key);

        if (signal_decoder_starts(want, run, live)) {
            auto started = client_->set_signal_decoder(live.vrx, true, want.plugin);
            if (!started && no_answer(started.error())) {
                continue;
            }
            signal_decoder_begin(run, want, live);
            if (started) {
                signal_decoder_answered(run, std::move(*started), live.center);
            } else {
                signal_decoder_ended(run, started.error().message);
            }
        } else if (!run.ended) {
            // Switched off and on again between two passes: the decoder never
            // stopped, and the reports answer the newer press.
            run.serial = want.serial;
            if (due && live.vrx != 0 && live.vrx == run.vrx) {
                // A failure is not reported: a receiver that has gone is its
                // own poll's to notice, and anything else is asked again.
                if (auto status = client_->signal_decoder_status(live.vrx); status) {
                    signal_decoder_answered(run, std::move(*status), live.center);
                }
            }
        }

        if (run.ended || live.vrx == 0 || live.vrx != run.vrx) {
            continue;
        }
        signal_program_taken(run, want);
        if (const std::optional<std::uint32_t> program = signal_program_due(run); program) {
            if (auto picked = client_->select_signal_program(live.vrx, *program); picked) {
                run.fault.clear();
            } else if (no_answer(picked.error())) {
                run.program = program;
            } else {
                run.fault = picked.error().message;
                run.program_refused = run.program_serial;
            }
        }
    }
    note_signal_decoders();
}

void EngineLink::forget_signal_decoders()
{
    // Nothing is turned off: the engine, or its source, took the receivers and
    // every decoder with them.
    signal_plugins_asked_ = false;
    signal_decoders_served_ = false;
    signal_runs_.clear();
    note_signal_decoders();
}

void EngineLink::note_signal_decoders()
{
    std::vector<SignalDecoderReport> reports;
    reports.reserve(signal_runs_.size());
    for (const SignalDecoderRun& run : signal_runs_) {
        reports.push_back(signal_decoder_report(run, signal_live(run.key).vrx));
    }
    if (reports == noted_signal_reports_) {
        return;
    }
    noted_signal_reports_ = reports;
    {
        const std::lock_guard<std::mutex> lock(decoded_mutex_);
        handover_signal_reports_ = std::move(reports);
        has_signal_reports_handover_ = true;
    }
    QMetaObject::invokeMethod(this, [this] { adopt_signal_decoders(); }, Qt::QueuedConnection);
}

}  // namespace revenant::ui
