// The rack half of EngineLink: every receiver this window holds, which one
// the pane is on, and the mix.
//
// Split out the way receiver_link.cpp and audio_link.cpp are. Same class,
// same threads, same rules; ui/models/engine_link.h holds the contract and
// models/receiver_rack.h the rules this file applies.
//
// THE SHAPE OF IT. The pane, which is everything receiver_link.cpp drives,
// holds one receiver and is unchanged by there being others. Focusing
// another receiver PARKS the pane's one: it keeps running on the engine
// with its own audio, and the pane lets go of its passband display and its
// decoders. Then the chosen one is moved into the pane, the passband
// subscription follows it, and the decode and RDS reconciles find a new
// receiver on their next pass exactly as they do after a mode change. So
// nothing that reads the pane has to know the rack exists.
//
// THE THREE THREADS, FOR THIS FILE. The Qt thread owns rack_, pane_key_ and
// the held views, and posts operations. The supervisor owns held_ and
// live_pane_key_ and performs them, in the order posted and interleaved with
// the pane's own requests; see RackOp in the header for why that order is
// the whole design. The sound card's thread reads the mix atomics and
// nothing else here.

#include "models/engine_link.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <QMetaObject>
#include <QString>
#include <QVariantMap>

#include "audio/spatial.h"
#include "models/dv_spawn.h"
#include "models/voice_spawn.h"
#include "models/receiver_palette.h"
#include "models/window_raise.h"

namespace revenant::ui {
namespace {

// How long after a click its second press still counts as the other half
// of a double click. Longer than any platform's double-click interval, so
// the display's own judgement of what was a double click is the one that
// decides; this only keeps a snapshot from outliving the gesture it was
// taken for.
constexpr qint64 kClickSnapshotMs = 2000;

[[nodiscard]] QString colour_text(std::size_t slot)
{
    return QString::fromStdString(rgb8_hex(receiver_colour(slot)));
}

[[nodiscard]] double rational_hz(const rpc::Rational& value)
{
    return value.denominator == 0 ? 0.0
                                  : static_cast<double>(value.numerator) /
                                        static_cast<double>(value.denominator);
}

}  // namespace

// ---------------------------------------------------------------------------
// What the rack shows, Qt thread
// ---------------------------------------------------------------------------

EngineLink::HeldView* EngineLink::held_view(std::uint64_t key)
{
    for (auto& [held_key, view] : held_views_) {
        if (held_key == key) {
            return &view;
        }
    }
    return nullptr;
}

const EngineLink::HeldView* EngineLink::held_view(std::uint64_t key) const
{
    for (const auto& [held_key, view] : held_views_) {
        if (held_key == key) {
            return &view;
        }
    }
    return nullptr;
}

int EngineLink::focusedSlot() const
{
    const RackEntry* entry = rack_.find(pane_key_);
    return entry == nullptr ? 0 : static_cast<int>(entry->slot);
}

QString EngineLink::focusedLabel() const
{
    // An empty entry with no pane, which labels as the first slot: what the
    // audio section said before it asked here, "RX " and focusedSlot plus one.
    const RackEntry* entry = rack_.find(pane_key_);
    return QString::fromStdString(rack_entry_label(entry == nullptr ? RackEntry{} : *entry));
}

std::vector<RackMarker> EngineLink::rackMarkers() const
{
    std::vector<RackMarker> out;
    if (!connected_) {
        return out;
    }

    RackMarker focused;
    bool have_focused = false;
    for (const RackEntry& entry : rack_.entries()) {
        RackMarker marker;
        marker.key = entry.key;
        marker.slot = entry.slot;
        if (entry.key == pane_key_) {
            // The grant when there is one and the request otherwise, which
            // is the rule build_receiver_marker has always drawn the pane's
            // receiver by: the request follows a drag at the pointer's rate.
            double low = static_cast<double>(receiver_status_.placement.granted_low);
            double high = static_cast<double>(receiver_status_.placement.granted_high);
            if (!(high > low)) {
                low = static_cast<double>(wanted_.passband_low);
                high = static_cast<double>(wanted_.passband_high);
            }
            const double centre = receiverCenterHz();
            marker.band = ReceiverBand{centre + low, centre + high, centre};
            marker.focused = true;
            focused = marker;
            have_focused = true;
            continue;
        }
        const HeldView* view = held_view(entry.key);
        if (view == nullptr) {
            continue;
        }
        double low = static_cast<double>(view->granted_low);
        double high = static_cast<double>(view->granted_high);
        if (!(high > low)) {
            low = static_cast<double>(view->params.passband_low);
            high = static_cast<double>(view->params.passband_high);
        }
        const auto centre = static_cast<double>(view->absolute_hz);
        marker.band = ReceiverBand{centre + low, centre + high, centre};
        out.push_back(marker);
    }

    // Last, so it is drawn over the others where bands overlap.
    if (have_focused && (receiver_id_ != 0 || pane_key_ != 0)) {
        out.push_back(focused);
    }
    return out;
}

QVariantList EngineLink::rackEntries() const
{
    if (rack_entries_valid_) {
        return rack_entries_;
    }
    QVariantList out;
    const std::vector<RackMarker> markers = rackMarkers();
    for (const RackEntry& entry : rack_.entries()) {
        const bool focused = entry.key == pane_key_;
        double centre = 0.0;
        double level = -200.0;
        QString mode;
        bool transcribing = false;
        if (focused) {
            centre = receiverCenterHz();
            level = receiver_status_.level_dbfs;
            mode = receiverDemod();
            transcribing = receiver_status_.transcribing;
        } else if (const HeldView* view = held_view(entry.key); view != nullptr) {
            centre = static_cast<double>(view->absolute_hz);
            level = view->level_dbfs;
            mode = demod_name(view->params.demod);
            transcribing = view->transcribing;
        }

        double low = centre;
        double high = centre;
        for (const RackMarker& marker : markers) {
            if (marker.key == entry.key) {
                low = marker.band.low_hz;
                high = marker.band.high_hz;
            }
        }

        out.append(QVariantMap{
            {QStringLiteral("key"), QVariant::fromValue<qulonglong>(entry.key)},
            {QStringLiteral("slot"), static_cast<int>(entry.slot)},
            {QStringLiteral("colour"), colour_text(entry.slot)},
            {QStringLiteral("label"), QString::fromStdString(rack_entry_label(entry))},
            {QStringLiteral("frequencyHz"), centre},
            {QStringLiteral("lowHz"), low},
            {QStringLiteral("highHz"), high},
            {QStringLiteral("mode"), mode},
            {QStringLiteral("levelDbfs"), level},
            {QStringLiteral("focused"), focused},
            {QStringLiteral("pending"), rack_entry_state(entry) == RackEntryState::Opening},
            {QStringLiteral("refused"), rack_entry_state(entry) == RackEntryState::Refused},
            {QStringLiteral("refusal"), QString::fromStdString(entry.refusal)},
            {QStringLiteral("muted"), entry.muted},
            {QStringLiteral("solo"), entry.solo},
            {QStringLiteral("heard"), rack_.heard(entry.key)},
            {QStringLiteral("gain"), entry.gain},
            {QStringLiteral("gainText"), QString::fromStdString(rack_gain_text(entry.gain))},
            {QStringLiteral("transcribing"), transcribing},
            {QStringLiteral("adopted"), entry.adopted},
            {QStringLiteral("owner"), QString::fromStdString(entry.owner)},
        });
    }
    rack_entries_ = out;
    rack_entries_valid_ = true;
    return out;
}

void EngineLink::set_rack_note(const QString& note)
{
    if (note == rack_note_) {
        return;
    }
    rack_note_ = note;
    emit rackChanged();
}

// ---------------------------------------------------------------------------
// Writes, Qt thread
// ---------------------------------------------------------------------------

void EngineLink::post_rack_op(RackOp op)
{
    {
        const std::lock_guard<std::mutex> lock(receiver_mutex_);
        // The pane's outstanding request belongs to the receiver the pane
        // held when it was written, which is the receiver this operation is
        // about to move. So it travels with the operation and is applied
        // first; see RackOp.
        op.outgoing = take_pane_request_locked();
        rack_ops_.push_back(std::move(op));
    }
    {
        const std::lock_guard<std::mutex> lock(supervisor_mutex_);
        receiver_work_pending_ = true;
    }
    supervisor_wake_.notify_all();
}

bool EngineLink::ensure_pane_entry()
{
    if (pane_key_ != 0) {
        return true;
    }
    const auto key = rack_.add();
    if (!key) {
        set_rack_note(QString::fromUtf8(kRackFullText));
        return false;
    }
    pane_key_ = *key;
    rack_.focus(*key);
    if (RackEntry* entry = rack_.find(*key); entry != nullptr) {
        mix_gain_[entry->slot].store(static_cast<float>(rack_gain_amplitude(entry->gain)),
                                     std::memory_order_relaxed);
    }
    post_audio_wants();
    emit rackChanged();
    return true;
}

void EngineLink::park_pane()
{
    if (pane_key_ == 0) {
        return;
    }

    // THE COMPOSITE RATE COMES OFF FIRST. A receiver raised to 171000 S/s for
    // RDS hands out the multiplex rather than programme audio, and a held
    // receiver is one the operator is listening to without looking at, so
    // it goes back to programme audio on the way out. The rebuild that takes
    // is the pane's request, which the park below carries with it.
    if (carries_composite(wanted_)) {
        lower_receiver_from_composite();
    }

    HeldView view;
    view.params = wanted_;
    view.absolute_hz = receiver_absolute_hz_;
    view.edges_touched = edges_touched_;
    view.demod_touched = demod_touched_;
    view.detection_bandwidth_hz = tuned_detection_bandwidth_;
    view.granted_low = static_cast<int>(receiver_status_.placement.granted_low);
    view.granted_high = static_cast<int>(receiver_status_.placement.granted_high);
    view.edge_limit = receiver_edge_limit_;
    view.level_dbfs = receiver_status_.level_dbfs;
    view.transcribe = receiver_status_.transcribe;
    view.transcribing = receiver_status_.transcribing;
    held_views_.emplace_back(pane_key_, view);

    if (RackEntry* entry = rack_.find(pane_key_); entry != nullptr) {
        entry->engine_id = receiver_id_;
    }

    RackOp op;
    op.kind = RackOp::Kind::Park;
    op.key = pane_key_;
    post_rack_op(std::move(op));

    clear_pane();
    pane_key_ = 0;
}

void EngineLink::focus_entry(std::uint64_t key)
{
    if (key == 0 || key == pane_key_) {
        return;
    }
    if (const RackEntry* entry = rack_.find(key);
        entry == nullptr || !rack_entry_focusable(*entry)) {
        return;
    }
    const HeldView* found = held_view(key);
    if (found == nullptr) {
        return;
    }
    // A copy, because the park below adds to held_views_ and may move it.
    const HeldView incoming = *found;

    park_pane();
    std::erase_if(held_views_, [key](const auto& held) { return held.first == key; });

    // The pane takes the receiver as it was parked. The centre is rebuilt
    // from the absolute frequency against the source's centre now, because
    // the engine rebased the receiver's offset if the front end moved while
    // it was held, and the offset parked with it is from before.
    wanted_ = incoming.params;
    wanted_.center = incoming.absolute_hz - info_.source_center;
    receiver_absolute_hz_ = incoming.absolute_hz;
    edges_touched_ = incoming.edges_touched;
    demod_touched_ = incoming.demod_touched;
    tuned_detection_bandwidth_ = incoming.detection_bandwidth_hz;
    sent_width_ = static_cast<int>(wanted_.passband_high - wanted_.passband_low);

    // What the rack last heard about it, so the marker and the fit line have
    // something to draw until the pane's own poll answers.
    receiver_status_ = {};
    receiver_status_.params = wanted_;
    receiver_status_.placement.granted_low = incoming.granted_low;
    receiver_status_.placement.granted_high = incoming.granted_high;
    receiver_status_.level_dbfs = incoming.level_dbfs;
    receiver_status_.transcribe = incoming.transcribe;
    receiver_status_.transcribing = incoming.transcribing;
    receiver_edge_limit_ = incoming.edge_limit;

    const RackEntry* entry = rack_.find(key);
    receiver_id_ = entry == nullptr ? 0 : entry->engine_id;
    pane_key_ = key;
    rack_.focus(key);

    // The strip's own sentence about the receiver it is about to describe
    // again would be stale.
    if (!receiver_gone_text_.isEmpty()) {
        receiver_gone_text_.clear();
        emit receiverGoneChanged();
    }

    RackOp op;
    op.kind = RackOp::Kind::Focus;
    op.key = key;
    post_rack_op(std::move(op));

    emit receiverChanged();
    emit receiverStatusChanged();
    emit passbandChanged();
    emit audioChanged();
    emit rdsChanged();
    emit aftChanged();
    emit autoFilterChanged();
    note_receiver_bookmarked();
    update_receiver_fit();
    post_audio_wants();
    emit rackChanged();
}

void EngineLink::focusReceiver(qulonglong key)
{
    focus_entry(key);
}

void EngineLink::focusNextReceiver(int step)
{
    focus_entry(rack_.neighbour(step));
}

void EngineLink::add_receiver_at(double absolute_hz, const QString& mode,
                                 double detection_bandwidth_hz)
{
    if (rack_.full()) {
        set_rack_note(QString::fromUtf8(kRackFullText));
        return;
    }

    park_pane();

    // A new receiver takes its mode's default filter, not the edges of the
    // one it was parked beside, and none of that one's composite rate. The
    // mode itself carries over unless one is named or measured, which is
    // what adding a second receiver on the same band wants.
    wanted_.passband_low = 0;
    wanted_.passband_high = 0;
    wanted_.bandwidth = 0;
    wanted_.audio_rate = 0;
    set_rack_note(QString{});

    if (detection_bandwidth_hz > 0.0) {
        tuneReceiverToDetection(absolute_hz, mode, detection_bandwidth_hz);
    } else {
        tuneReceiver(absolute_hz, mode);
    }
}

void EngineLink::addReceiver(double absolute_hz, const QString& mode)
{
    add_receiver_at(absolute_hz, mode, 0.0);
}

void EngineLink::add_held_receiver(std::uint64_t key, double absolute_hz,
                                   const rpc::VrxParams& params)
{
    const auto absolute = static_cast<std::int64_t>(std::llround(absolute_hz));
    rpc::VrxParams placed = params;
    placed.center = absolute - info_.source_center;

    HeldView* view = held_view(key);
    if (view == nullptr) {
        held_views_.emplace_back(key, HeldView{});
        view = &held_views_.back().second;
    }
    view->params = placed;
    view->absolute_hz = absolute;
    publish_azimuths();

    RackOp op;
    op.kind = RackOp::Kind::AddHeld;
    op.key = key;
    op.params = placed;
    post_rack_op(std::move(op));
}

void EngineLink::addStartupReceiver(double absolute_hz, const QString& mode)
{
    startup_extra_.emplace_back(absolute_hz, mode);
}

std::vector<RackBand> EngineLink::rack_bands() const
{
    std::vector<RackBand> bands;
    for (const RackMarker& marker : rackMarkers()) {
        const RackEntry* entry = rack_.find(marker.key);
        const bool focusable = entry != nullptr && rack_entry_focusable(*entry);
        bands.push_back({marker.key, marker.band.low_hz, marker.band.high_hz, focusable});
    }
    return bands;
}

bool EngineLink::spanClick(double pointer_hz, double center_hz, double bandwidth_hz,
                           qulonglong detection_id)
{
    const std::vector<RackBand> bands = rack_bands();

    SpanClickInput in;
    in.under = receiver_under(bands, pointer_hz, pane_key_);
    in.had_receiver = pane_key_ != 0;
    in.count = rack_.size();
    const SpanClick kind = classify_span_click(in);
    if (click_brings_receivers_forward(kind)) {
        emit receiverWindowWanted();
    }

    // No default: a new kind of click is a warning the CI build stops on.
    switch (kind) {
        case SpanClick::Focus:
            click_snapshot_.valid = false;
            focus_entry(in.under);
            return false;
        case SpanClick::Retune:
        case SpanClick::Open:
            // The pane as this click found it, so a second click that turns
            // this into a double click can put it back.
            click_snapshot_ = ClickSnapshot{};
            click_snapshot_.valid = true;
            click_snapshot_.at_ms = click_clock_.elapsed();
            click_snapshot_.had_receiver = pane_key_ != 0;
            click_snapshot_.opened = kind == SpanClick::Open;
            click_snapshot_.key = pane_key_;
            click_snapshot_.wanted = wanted_;
            click_snapshot_.absolute_hz = receiver_absolute_hz_;
            click_snapshot_.edges_touched = edges_touched_;
            click_snapshot_.demod_touched = demod_touched_;
            click_snapshot_.detection_bandwidth_hz = tuned_detection_bandwidth_;
            tuneReceiverToDetection(center_hz, QString{}, bandwidth_hz, detection_id);
            return true;
        case SpanClick::Add:
        case SpanClick::Full:
        case SpanClick::Nothing:
            break;
    }
    return false;
}

bool EngineLink::spanDoubleClick(double pointer_hz, double center_hz, double bandwidth_hz)
{
    const std::vector<RackBand> bands = rack_bands();

    const ClickSnapshot first = click_snapshot_;
    click_snapshot_.valid = false;
    const bool recent =
        first.valid && click_clock_.elapsed() - first.at_ms <= kClickSnapshotMs;

    SpanClickInput in;
    in.double_click = true;
    in.under = receiver_under(bands, pointer_hz, pane_key_);
    in.had_receiver = pane_key_ != 0;
    in.first_click_opened = recent && first.opened;
    in.count = rack_.size();
    const SpanClick kind = classify_span_click(in);
    if (click_brings_receivers_forward(kind)) {
        emit receiverWindowWanted();
    }

    switch (kind) {
        case SpanClick::Nothing:
        case SpanClick::Focus:
        case SpanClick::Retune:
        case SpanClick::Open:
            return false;
        case SpanClick::Full:
            set_rack_note(QString::fromUtf8(kRackFullText));
            return false;
        case SpanClick::Add:
            break;
    }

    // THE FIRST CLICK MOVED THE FOCUSED RECEIVER, and a double click means
    // "a new one here", not "move this one here and add another beside it".
    // So it goes back to exactly where the first click found it, filter and
    // mode and all, before the new one opens. A mode the first click chose
    // from a measurement is a rebuild; anything else is a push constant.
    if (recent && first.had_receiver && first.key == pane_key_) {
        aft_yield();
        cancel_auto_filter(AutoFilterOutcome::Idle);
        const bool rebuild = first.wanted.demod != wanted_.demod ||
                             first.wanted.audio_rate != wanted_.audio_rate;
        wanted_ = first.wanted;
        receiver_absolute_hz_ = first.absolute_hz;
        edges_touched_ = first.edges_touched;
        demod_touched_ = first.demod_touched;
        tuned_detection_bandwidth_ = first.detection_bandwidth_hz;
        if (reset_passband_display()) {
            emit passbandChanged();
        }
        post_receiver_request(rebuild);
    }

    add_receiver_at(center_hz, QString{}, bandwidth_hz);
    return true;
}

void EngineLink::setReceiverMuted(qulonglong key, bool muted)
{
    RackEntry* entry = rack_.find(key);
    if (entry == nullptr || entry->muted == muted) {
        return;
    }
    entry->muted = muted;
    post_audio_wants();
    emit rackChanged();
}

void EngineLink::toggleReceiverSolo(qulonglong key)
{
    if (rack_.find(key) == nullptr) {
        return;
    }
    static_cast<void>(rack_.toggle_solo(key));
    post_audio_wants();
    emit rackChanged();
}

void EngineLink::setReceiverGain(qulonglong key, double position)
{
    RackEntry* entry = rack_.find(key);
    if (entry == nullptr) {
        return;
    }
    const double clamped = std::clamp(position, 0.0, 1.0);
    if (clamped == entry->gain) {
        return;
    }
    entry->gain = clamped;

    // Straight to the player: a gain moves nothing on the engine.
    mix_gain_[entry->slot].store(static_cast<float>(rack_gain_amplitude(clamped)),
                                 std::memory_order_relaxed);
    emit rackChanged();
}

void EngineLink::removeRackReceiver(qulonglong key)
{
    if (key == pane_key_) {
        removeReceiver();
        return;
    }
    if (!drop_held_entry(key)) {
        return;
    }
    post_audio_wants();
    emit rackChanged();
}

bool EngineLink::drop_held_entry(std::uint64_t key)
{
    // An adopted one too: it is held under its engine id like any other, so
    // the remove reaches the engine. Its Removed event then finds nothing.
    if (const RackEntry* entry = rack_.find(key); entry == nullptr) {
        return false;
    }
    rack_.remove(key);
    std::erase_if(held_views_, [key](const auto& held) { return held.first == key; });

    RackOp op;
    op.kind = RackOp::Kind::RemoveHeld;
    op.key = key;
    post_rack_op(std::move(op));
    return true;
}

void EngineLink::dismissReceiver(qulonglong key)
{
    const std::uint64_t which = key == 0 ? pane_key_ : key;
    if (which == 0) {
        return;
    }
    // Recorded only while a switch is on, and for each that is. With it off
    // nothing would spawn there anyway, and turning it on clears the list,
    // because on means all of them.
    if (auto_dv_ || auto_voice_) {
        double hz = 0.0;
        if (which == pane_key_) {
            hz = static_cast<double>(receiver_absolute_hz_);
        } else if (const HeldView* view = held_view(which); view != nullptr) {
            hz = static_cast<double>(view->absolute_hz);
        }
        if (hz != 0.0 && auto_dv_) {
            auto_dv_dismissed_hz_.push_back(hz);
        }
        if (hz != 0.0 && auto_voice_) {
            auto_voice_dismissed_hz_.push_back(hz);
        }
    }

    if (which == pane_key_) {
        removeReceiver();
    } else {
        removeRackReceiver(which);
    }
}

void EngineLink::clearReceivers()
{
    // Off before anything goes, so spawn_dv_receivers cannot refill the rack
    // from under the loop. With it off there is no dismissal to record either.
    // The hold auto DV put on plugin receivers stays: lifting it here would
    // let the trunk tracker fill the rack straight back up with strips this
    // cannot remove. Turning auto DV on and off again lifts it.
    if (auto_dv_) {
        apply_auto_dv(false, false);
    }
    setAutoVoice(false);

    // A copy of the keys: every remove changes the rack. The pane goes last,
    // because removeReceiver focuses whatever took its place, and a pane moved
    // onto a receiver this loop still means to remove would be removed twice.
    // The held ones go quietly and the rack is announced once, rather than
    // the strips' Repeater being rebuilt for each of up to 64.
    std::vector<std::uint64_t> keys;
    for (const RackEntry& entry : rack_.entries()) {
        if (entry.key != pane_key_) {
            keys.push_back(entry.key);
        }
    }
    for (const std::uint64_t key : keys) {
        (void)drop_held_entry(key);
    }
    rack_note_.clear();
    if (const RackEntry* pane = rack_.find(pane_key_); pane != nullptr) {
        // Posts the audio wants and announces the rack itself.
        removeReceiver();
        return;
    }
    post_audio_wants();
    emit rackChanged();
}

bool EngineLink::rackClearable() const
{
    if (auto_dv_ || auto_voice_) {
        return true;
    }
    return !rack_.entries().empty();
}

void EngineLink::setAutoDv(bool on)
{
    apply_auto_dv(on, true);
}

void EngineLink::apply_auto_dv(bool on, bool plugins_follow)
{
    if (auto_dv_ == on) {
        return;
    }
    auto_dv_ = on;
    auto_dv_dismissed_hz_.clear();
    auto_dv_noted_hz_.clear();
    auto_dv_retired_hz_.clear();
    emit autoDvChanged();

    // Either auto DV or the trunk tracker, never both on one channel: on, the
    // engine closes the tracker's receivers and opens no more until it is off.
    // clearReceivers turns auto DV off and keeps that hold; see there.
    if (plugins_follow) {
        plugin_receivers_allowed_.store(!on, std::memory_order_release);
        plugin_receivers_pending_.store(true, std::memory_order_release);
        {
            const std::lock_guard<std::mutex> lock(supervisor_mutex_);
            source_work_pending_ = true;
        }
        supervisor_wake_.notify_all();
    }

    // At once rather than at the next detection pass, so the switch answers
    // with the digital voice already on the span.
    spawn_dv_receivers();
}

void EngineLink::spawn_dv_receivers()
{
    if (!auto_dv_ || !connected_ || !sourceOpen()) {
        return;
    }

    // First hand back what an earlier pass opened on a control channel, while
    // the detection still read plain "P25". Not
    // one in the pane: the operator is looking at it, and a strip vanishing
    // from under the cursor is worse than a spare receiver.
    std::erase_if(auto_dv_spawned_keys_,
                  [this](std::uint64_t key) { return rack_.find(key) == nullptr; });
    std::vector<DvSpawned> spawned;
    for (const std::uint64_t key : auto_dv_spawned_keys_) {
        if (key == pane_key_) {
            continue;
        }
        if (const HeldView* view = held_view(key); view != nullptr) {
            spawned.push_back(DvSpawned{key, static_cast<double>(view->absolute_hz)});
        }
    }
    const std::vector<std::uint64_t> retire = plan_dv_retirements(shown_.detections, spawned);
    for (const std::uint64_t key : retire) {
        for (const DvSpawned& one : spawned) {
            if (one.key == key) {
                auto_dv_retired_hz_.push_back(one.centre_hz);
            }
        }
        std::erase(auto_dv_spawned_keys_, key);
        removeRackReceiver(key);
    }

    std::vector<double> covered = rack_centres_hz();
    covered.insert(covered.end(), auto_dv_dismissed_hz_.begin(), auto_dv_dismissed_hz_.end());
    covered.insert(covered.end(), auto_dv_retired_hz_.begin(), auto_dv_retired_hz_.end());

    const std::size_t room = kMaxReceivers - std::min(rack_.size(), kMaxReceivers);
    const DvSpawnPlan plan = plan_dv_spawns(shown_.detections, covered, room);

    // Held, never focused: the pane stays on whatever the operator is looking
    // at. The params are the startup receivers' (place_startup_receiver): the
    // mode and the mode's own filter, which is the protocol's channel.
    for (const DvSpawn& spawn : plan.open) {
        const auto key = rack_.add();
        if (!key) {
            break;
        }
        rpc::VrxParams params;
        params.demod = spawn.demod;
        add_held_receiver(*key, spawn.centre_hz, params);
        auto_dv_spawned_keys_.push_back(*key);
    }

    for (const DvSpawn& spawn : plan.no_room) {
        const double hz = spawn.centre_hz;
        const bool noted =
            std::any_of(auto_dv_noted_hz_.begin(), auto_dv_noted_hz_.end(),
                        [&](double seen) { return std::abs(seen - hz) <= spawn.tolerance_hz; });
        if (!noted) {
            auto_dv_noted_hz_.push_back(hz);
            set_rack_note(QStringLiteral("auto DV: no receiver for %1 at %2 MHz, the rack is full")
                              .arg(QString::fromUtf8(spawn.protocol.data(),
                                                     static_cast<qsizetype>(spawn.protocol.size())))
                              .arg(hz / 1e6, 0, 'f', 4));
        }
    }

    if (!plan.open.empty()) {
        post_audio_wants();
        emit rackChanged();
    }
}

std::vector<double> EngineLink::rack_centres_hz() const
{
    std::vector<double> centres;
    for (const RackEntry& entry : rack_.entries()) {
        if (entry.key == pane_key_) {
            if (receiver_absolute_hz_ != 0) {
                centres.push_back(static_cast<double>(receiver_absolute_hz_));
            }
        } else if (const HeldView* view = held_view(entry.key); view != nullptr) {
            centres.push_back(static_cast<double>(view->absolute_hz));
        }
    }
    return centres;
}

void EngineLink::setAutoVoice(bool on)
{
    if (auto_voice_ == on) {
        return;
    }
    auto_voice_ = on;
    auto_voice_dismissed_hz_.clear();
    auto_voice_noted_hz_.clear();
    listen_for_speech_.store(on, std::memory_order_release);
    emit autoVoiceChanged();
    emit rackChanged();

    // The trunk tracker keeps its receivers: it follows digital calls, and
    // one it holds covers its own frequency here like any other.

    // At once, for what the engine has already listened to. On a first turn
    // on that is nothing yet: it starts listening on the next poll.
    spawn_voice_receivers();
}

void EngineLink::spawn_voice_receivers()
{
    if (!auto_voice_ || !connected_ || !sourceOpen()) {
        return;
    }
    std::vector<double> covered = rack_centres_hz();
    covered.insert(covered.end(), auto_voice_dismissed_hz_.begin(), auto_voice_dismissed_hz_.end());

    const std::size_t room = kMaxReceivers - std::min(rack_.size(), kMaxReceivers);
    const VoiceSpawnPlan plan = plan_voice_spawns(shown_.detections, covered, room);

    // Held, never focused, with the mode's own filter, as auto DV's are.
    for (const VoiceSpawn& spawn : plan.open) {
        const auto key = rack_.add();
        if (!key) {
            break;
        }
        rpc::VrxParams params;
        params.demod = spawn.demod;
        add_held_receiver(*key, spawn.centre_hz, params);
    }

    for (const VoiceSpawn& spawn : plan.no_room) {
        const bool noted =
            std::any_of(auto_voice_noted_hz_.begin(), auto_voice_noted_hz_.end(),
                        [&](double seen) { return covers_voice(spawn, seen); });
        if (!noted) {
            auto_voice_noted_hz_.push_back(spawn.centre_hz);
            set_rack_note(
                QStringLiteral("auto voice: no receiver for %1 at %2 MHz, the rack is full")
                    .arg(QString::fromUtf8(spawn.mode.data(),
                                           static_cast<qsizetype>(spawn.mode.size())))
                    .arg(spawn.centre_hz / 1e6, 0, 'f', 4));
        }
    }

    if (!plan.open.empty()) {
        post_audio_wants();
        emit rackChanged();
    }
}

void EngineLink::publish_azimuths()
{
    // The whole captured span and not the zoomed view, so a station stays
    // where it is while the operator zooms.
    const double low = spanLowHz();
    const double high = spanHighHz();
    for (const RackEntry& entry : rack_.entries()) {
        std::int64_t hz = 0;
        if (entry.key == pane_key_) {
            hz = receiver_absolute_hz_;
        } else if (const HeldView* view = held_view(entry.key); view != nullptr) {
            hz = view->absolute_hz;
        }
        if (hz != 0) {
            mix_azimuth_[entry.slot].store(span_azimuth(static_cast<double>(hz), low, high),
                                           std::memory_order_relaxed);
        }
    }
}

void EngineLink::post_audio_wants()
{
    publish_azimuths();
    std::vector<AudioWant> wants;
    for (const RackEntry& entry : rack_.entries()) {
        mix_gain_[entry.slot].store(static_cast<float>(rack_gain_amplitude(entry.gain)),
                                    std::memory_order_relaxed);
        if (rack_.heard(entry.key)) {
            wants.push_back(AudioWant{entry.key, entry.slot});
        }
    }
    {
        const std::lock_guard<std::mutex> lock(audio_mutex_);
        requested_audio_wants_ = std::move(wants);
    }
    {
        const std::lock_guard<std::mutex> lock(supervisor_mutex_);
        audio_work_pending_ = true;
    }
    supervisor_wake_.notify_all();
}

void EngineLink::adopt_held_reports()
{
    std::vector<HeldReport> reports;
    {
        const std::lock_guard<std::mutex> lock(receiver_mutex_);
        reports.swap(handover_held_);
    }

    bool changed = false;
    bool membership = false;
    for (const HeldReport& report : reports) {
        // Ahead of the pane test, because a refused add is the pane's own: a
        // held one that is refused goes, below. The strip keeps the sentence
        // and offers remove, rather than reading "opening" for good.
        if (report.refused) {
            changed = rack_.refuse(report.key, report.why.toStdString()) || changed;
            continue;
        }

        RackEntry* entry = rack_.find(report.key);
        if (entry == nullptr || report.key == pane_key_) {
            continue;
        }

        if (report.gone && entry->adopted) {
            // Quietly, the way the Removed event takes one out: a trunk call
            // ending is the ordinary life of the receiver, not news.
            drop_adopted_entry(report.key, false);
            membership = true;
            continue;
        }

        if (report.gone) {
            // Said in the rack, because the strip that would have carried it
            // is about to go. The engine's own sentence when there is one,
            // and what this window can say for itself when there is not.
            QString note = report.why;
            if (note.isEmpty()) {
                const HeldView* view = held_view(report.key);
                note = QString::fromStdString(receiver_gone_sentence(
                    view == nullptr ? 0 : view->absolute_hz, spanLowHz(), spanHighHz()));
            }
            rack_.remove(report.key);
            std::erase_if(held_views_,
                          [key = report.key](const auto& held) { return held.first == key; });
            rack_note_ = note;
            membership = true;
            continue;
        }

        if (report.id != 0) {
            static_cast<void>(rack_.settle(report.key, report.id));
        }
        if (report.has_status) {
            if (HeldView* view = held_view(report.key); view != nullptr) {
                view->level_dbfs = report.status.level_dbfs;
                view->transcribe = report.status.transcribe;
                view->transcribing = report.status.transcribing;
                view->granted_low = static_cast<int>(report.status.placement.granted_low);
                view->granted_high = static_cast<int>(report.status.placement.granted_high);

                // The same limit adopt_receiver_status derives, so a focus
                // hands the pane a drag limit before its own poll answers.
                const double limit =
                    0.5 * static_cast<double>(report.status.placement.channel_rate) -
                    std::abs(rational_hz(report.status.placement.residual));
                view->edge_limit = limit > 0.0 ? static_cast<int>(limit) : 0;
            }
        }
        changed = true;
    }

    if (membership) {
        post_audio_wants();
    }
    if (changed || membership) {
        emit rackChanged();
    }
}

// ---------------------------------------------------------------------------
// The supervisor's side
// ---------------------------------------------------------------------------

void EngineLink::post_settled_id(std::uint64_t key, qulonglong id)
{
    {
        const std::lock_guard<std::mutex> lock(receiver_mutex_);
        pending_receiver_ids_.push_back(SettledId{key, id});
    }
    QMetaObject::invokeMethod(
        this, [this] { adopt_receiver_status(); }, Qt::QueuedConnection);
}

void EngineLink::post_held_reports(std::vector<HeldReport> reports)
{
    if (reports.empty()) {
        return;
    }
    {
        const std::lock_guard<std::mutex> lock(receiver_mutex_);
        for (HeldReport& report : reports) {
            handover_held_.push_back(std::move(report));
        }
    }
    QMetaObject::invokeMethod(
        this, [this] { adopt_held_reports(); }, Qt::QueuedConnection);
}

qulonglong EngineLink::id_for_key(std::uint64_t key, rpc::Demod* demod) const
{
    if (key != 0 && key == live_pane_key_) {
        if (demod != nullptr) {
            *demod = live_receiver_demod_;
        }
        return live_receiver_id_;
    }
    for (const HeldVrx& held : held_) {
        if (held.key == key) {
            if (demod != nullptr) {
                *demod = held.params.demod;
            }
            return held.id;
        }
    }
    return 0;
}

void EngineLink::apply_rack_op(const RackOp& op)
{
    // No default: a new operation is a warning the CI build stops on.
    switch (op.kind) {
        case RackOp::Kind::Park: {
            if (live_receiver_id_ == 0 || live_pane_key_ != op.key) {
                // Nothing on the engine to park: the pane's add was refused,
                // or never got as far as the engine. The strip has nothing
                // behind it, so it goes, unless the engine itself has gone,
                // in which case the reconnection puts it back.
                if (live_pane_key_ == op.key) {
                    live_pane_key_ = 0;
                }
                if (client_ != nullptr) {
                    HeldReport gone;
                    gone.key = op.key;
                    gone.gone = true;
                    gone.why = QStringLiteral("the engine never made that receiver");
                    post_held_reports({gone});
                }
                return;
            }

            // The decoders and the passband display were the pane's. The
            // audio was the receiver's, and it goes on playing.
            stop_decoded();
            if (client_ != nullptr) {
                client_->unsubscribe_passband(live_receiver_id_);
            }
            held_.push_back(HeldVrx{op.key, live_receiver_id_, live_receiver_params_});
            post_settled_id(op.key, live_receiver_id_);
            live_receiver_id_ = 0;
            live_pane_key_ = 0;
            note_receiver_fault(QString{});
            return;
        }

        case RackOp::Kind::Focus: {
            const auto it = std::find_if(held_.begin(), held_.end(),
                                         [&op](const HeldVrx& h) { return h.key == op.key; });
            if (it == held_.end()) {
                // Gone before the pane could take it. With no engine that is
                // the connection, and the reconnection rebuilds the pane's
                // receiver from the Qt thread's request; with one, the pane
                // is told it has nothing.
                if (client_ != nullptr) {
                    post_settled_id(op.key, 0);
                }
                return;
            }

            live_receiver_id_ = it->id;
            live_pane_key_ = op.key;
            live_receiver_params_ = it->params;
            live_receiver_demod_ = it->params.demod;
            held_.erase(it);

            // The passband display follows the focus. A refusal is the same
            // non-fatal fault recreate_receiver reports.
            if (client_ != nullptr) {
                if (auto watched = client_->subscribe_passband(
                        live_receiver_id_, 1,
                        [this](const rpc::PassbandFrame& frame) { on_passband_frame(frame); });
                    !watched) {
                    note_receiver_fault(QString::fromStdString(watched.error().message));
                } else {
                    note_receiver_fault(QString{});
                }
            }
            post_settled_id(op.key, live_receiver_id_);
            return;
        }

        case RackOp::Kind::AddHeld: {
            if (client_ == nullptr) {
                return;
            }
            if (std::any_of(held_.begin(), held_.end(),
                            [&op](const HeldVrx& h) { return h.key == op.key; })) {
                return;
            }
            auto added = client_->add_vrx(op.params);
            if (!added) {
                HeldReport gone;
                gone.key = op.key;
                gone.gone = true;
                gone.why = QString::fromStdString(added.error().message);
                post_held_reports({gone});
                return;
            }
            held_.push_back(HeldVrx{op.key, *added, op.params});
            post_settled_id(op.key, *added);
            return;
        }

        case RackOp::Kind::RemoveHeld: {
            const auto it = std::find_if(held_.begin(), held_.end(),
                                         [&op](const HeldVrx& h) { return h.key == op.key; });
            if (it == held_.end()) {
                return;
            }
            // Audio first, for the reason drop_receiver gives.
            stop_audio_for(it->id);
            if (client_ != nullptr) {
                static_cast<void>(client_->remove_vrx(it->id));
            }
            held_.erase(it);
            return;
        }

        case RackOp::Kind::AdoptHeld: {
            // A receiver from a connection that has gone would be held under
            // a dead engine's id, and the new engine issues ids from one
            // again, so it would end up naming one of theirs.
            if (client_ == nullptr || op.generation != vrx_events_generation_ ||
                op.engine_id == 0) {
                return;
            }
            if (std::any_of(held_.begin(), held_.end(), [&op](const HeldVrx& h) {
                    return h.key == op.key || h.id == op.engine_id;
                })) {
                return;
            }
            held_.push_back(HeldVrx{op.key, op.engine_id, op.params});
            return;
        }

        case RackOp::Kind::ForgetHeld: {
            const auto it = std::find_if(held_.begin(), held_.end(),
                                         [&op](const HeldVrx& h) { return h.key == op.key; });
            if (it == held_.end()) {
                return;
            }
            // Audio first, for the reason drop_receiver gives, and no
            // remove_vrx: see the kind's note.
            stop_audio_for(it->id);
            held_.erase(it);
            return;
        }
    }
}

void EngineLink::poll_held_status()
{
    if (client_ == nullptr || held_.empty()) {
        return;
    }

    std::vector<HeldReport> reports;
    std::vector<std::uint64_t> ids;
    bool have_ids = false;

    for (auto it = held_.begin(); it != held_.end();) {
        auto status = client_->vrx_status(it->id);
        if (status) {
            // The engine's params, which carry the offset it rebased the
            // receiver to if the front end moved.
            it->params = status->params;
            HeldReport report;
            report.key = it->key;
            report.id = it->id;
            report.has_status = true;
            report.status = *status;
            reports.push_back(std::move(report));
            ++it;
            continue;
        }

        // The pane's own poll has the argument for asking the inventory
        // rather than reading the refusal; see forget_removed_receiver.
        const ErrorCategory category = status.error().category;
        if (category == ErrorCategory::Unreachable || category == ErrorCategory::Disconnected) {
            return;
        }
        if (!have_ids) {
            auto listed = client_->vrx_ids();
            if (!listed) {
                return;
            }
            ids.assign(listed->begin(), listed->end());
            have_ids = true;
        }
        if (std::find(ids.begin(), ids.end(), static_cast<std::uint64_t>(it->id)) !=
            ids.end()) {
            ++it;
            continue;
        }

        HeldReport gone;
        gone.key = it->key;
        gone.id = it->id;
        gone.gone = true;
        reports.push_back(std::move(gone));
        it = held_.erase(it);
    }

    post_held_reports(std::move(reports));
}

void EngineLink::forget_held(const QString& why)
{
    if (!why.isEmpty()) {
        std::vector<HeldReport> reports;
        for (const HeldVrx& held : held_) {
            HeldReport gone;
            gone.key = held.key;
            gone.id = held.id;
            gone.gone = true;
            gone.why = why;
            reports.push_back(std::move(gone));
        }
        post_held_reports(std::move(reports));
    }
    held_.clear();
}

// ---------------------------------------------------------------------------
// Receivers an engine plugin opened
// ---------------------------------------------------------------------------
//
// ADOPTED, NOT MADE. The trunk tracker opens a p25p1 receiver per voice call
// and removes it when the call ends; this window learns of both from the
// engine's receiver events and shows the receiver as a strip the operator
// controls like any other. models/adopted_receivers.h has the rules.
// Everything below is bookkeeping: no call in this section writes to a
// receiver; focus and remove go through the ordinary paths.

void EngineLink::apply_vrx_events(bool probe)
{
    if (client_ == nullptr || vrx_events_unsupported_) {
        return;
    }

    bool ended = false;
    {
        const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
        ended = std::exchange(vrx_events_ended_, false);
    }

    // AN ENDED STREAM IS SUBSCRIBED AGAIN AT ONCE, unlike the transcripts'.
    // The engine ends a subscriber that fell too far behind rather than drop
    // an event (past 1024 queued), and core/rpc/client.h says the answer is
    // to subscribe again. Events lost in the gap cannot be known, so the rack
    // starts over: a reset goes into the hand-off AHEAD of the subscription,
    // the drain takes every adopted entry out when it reaches it, and the
    // replay that follows in the same queue adopts what the plugin still has.
    // Rebuilt rather than reconciled, because the replay has no end marker,
    // so nothing could say which strips it did not mention.
    if (ended) {
        vrx_events_subscribed_ = false;
        {
            const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
            PendingVrxEvent reset;
            reset.generation = vrx_events_generation_;
            reset.reset = true;
            pending_vrx_events_.push_back(std::move(reset));
        }
        if (!vrx_event_wake_pending_.exchange(true, std::memory_order_acq_rel)) {
            QMetaObject::invokeMethod(this, [this] { drain_vrx_events(); },
                                      Qt::QueuedConnection);
        }
    }
    if (vrx_events_subscribed_ || (vrx_events_failed_ && !probe)) {
        return;
    }

    const std::uint64_t generation = vrx_events_generation_;
    auto subscribed = client_->subscribe_vrx_events(
        [this, generation](const rpc::VrxEvent& event) { on_vrx_event(generation, event); },
        [this](const std::string& why) { on_vrx_events_ended(why); });
    if (!subscribed) {
        // An engine built before the events existed is not a fault: the rack
        // shows this window's own receivers, as it always did, and nothing
        // is asked again until the next connection. Anything else is tried
        // again once a second.
        if (subscribed.error().category == ErrorCategory::Unimplemented) {
            vrx_events_unsupported_ = true;
        } else {
            vrx_events_failed_ = true;
        }
        return;
    }
    vrx_events_subscribed_ = true;
    vrx_events_failed_ = false;
}

void EngineLink::forget_vrx_events()
{
    // Nothing to cancel: the Client is gone and took the subscription. What
    // is left in the hand-off was said by that engine about receivers it took
    // with it, so it goes too, and the generation moves on so an AdoptHeld
    // already queued from it is dropped when the supervisor comes to it.
    //
    // AND A RESET TAKES ITS PLACE, ahead of anything the next connection
    // replays. The Qt thread used to be the one to drop the adopted entries,
    // in adopt() on seeing connected_ false, but adopt() reads the hand-off's
    // connection state when it RUNS, not when it was queued. A Qt thread that
    // stalled across a disconnect and a reconnect ran both queued adopt()
    // calls reading true, so the drop never ran: the old engine's adopted
    // strips stayed, and a plugin receiver on the new engine that reused one
    // of their ids was taken for a Changed on a strip already held, so it
    // was never adopted and never heard. The hand-off is ordered by the
    // supervisor, which is the one thread that saw the connection go, so the
    // drop rides in it and lands before the replay whatever adopt() reads.
    vrx_events_subscribed_ = false;
    vrx_events_failed_ = false;
    vrx_events_unsupported_ = false;
    ++vrx_events_generation_;
    {
        const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
        pending_vrx_events_.clear();
        PendingVrxEvent reset;
        reset.generation = vrx_events_generation_;
        reset.reset = true;
        reset.connection_gone = true;
        pending_vrx_events_.push_back(std::move(reset));
        vrx_events_ended_ = false;
    }
    if (!vrx_event_wake_pending_.exchange(true, std::memory_order_acq_rel)) {
        QMetaObject::invokeMethod(this, [this] { drain_vrx_events(); }, Qt::QueuedConnection);
    }
}

void EngineLink::on_vrx_event(std::uint64_t generation, const rpc::VrxEvent& event)
{
    // Not capped, unlike the transcripts' hand-off: an event dropped here is
    // a strip that never goes or a call never heard, and the engine already
    // bounds how far behind a subscriber may fall by ending it.
    {
        const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
        pending_vrx_events_.push_back(PendingVrxEvent{generation, event});
    }
    if (!vrx_event_wake_pending_.exchange(true, std::memory_order_acq_rel)) {
        QMetaObject::invokeMethod(this, [this] { drain_vrx_events(); }, Qt::QueuedConnection);
    }
}

void EngineLink::on_vrx_events_ended(const std::string& reason)
{
    // The reason is not shown: the answer to every one of them is the same
    // resubscription, and there is nowhere an operator would act on it. No
    // wake either; the next pass is a quarter second away at most.
    static_cast<void>(reason);
    const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
    vrx_events_ended_ = true;
}

void EngineLink::note_adopted_status(HeldView& view, const rpc::VrxStatus& status) const
{
    view.params = status.params;
    view.absolute_hz = status.params.center + info_.source_center;
    view.level_dbfs = status.level_dbfs;
    view.transcribe = status.transcribe;
    view.transcribing = status.transcribing;
    view.granted_low = static_cast<int>(status.placement.granted_low);
    view.granted_high = static_cast<int>(status.placement.granted_high);
}

void EngineLink::drain_vrx_events()
{
    // Cleared before the swap, on drain_decoded's argument.
    vrx_event_wake_pending_.store(false, std::memory_order_release);

    std::vector<PendingVrxEvent> events;
    {
        const std::lock_guard<std::mutex> lock(vrx_event_mutex_);
        events.swap(pending_vrx_events_);
    }
    if (events.empty()) {
        return;
    }

    bool membership = false;
    bool changed = false;
    for (const PendingVrxEvent& one : events) {
        if (one.reset && one.connection_gone) {
            // The engine went, so held_ is already empty on the supervisor's
            // side and nothing is posted to it; see the field's note. Asked
            // first because drop_adopted_receivers does not say whether it
            // took anything, and the rack only changed if it did.
            const bool had_adopted =
                std::any_of(rack_.entries().begin(), rack_.entries().end(),
                            [](const RackEntry& entry) { return entry.adopted; });
            drop_adopted_receivers();
            membership = membership || had_adopted;
            continue;
        }
        if (one.reset) {
            std::vector<std::uint64_t> keys;
            for (const RackEntry& entry : rack_.entries()) {
                if (entry.adopted) {
                    keys.push_back(entry.key);
                }
            }
            for (const std::uint64_t key : keys) {
                drop_adopted_entry(key, true);
            }
            plugin_vrx_ids_.clear();
            membership = membership || !keys.empty();
            continue;
        }

        const rpc::VrxEvent& event = one.event;
        const auto vrx = static_cast<qulonglong>(event.vrx);

        if (event.kind == rpc::VrxEventKind::Removed) {
            std::erase(plugin_vrx_ids_, vrx);
            if (const RackEntry* entry = rack_.find_adopted(event.vrx); entry != nullptr) {
                drop_adopted_entry(entry->key, true);
                membership = true;
            }
            continue;
        }

        if (!rack_adopts(event.owner) || !event.status) {
            continue;
        }
        if (std::find(plugin_vrx_ids_.begin(), plugin_vrx_ids_.end(), vrx) ==
            plugin_vrx_ids_.end()) {
            plugin_vrx_ids_.push_back(vrx);
        }

        // Known: a retune or a mode change by the plugin. A front-end retune
        // sends none, and needs none: the absolute frequency did not move.
        if (const RackEntry* entry = rack_.find_adopted(event.vrx); entry != nullptr) {
            if (HeldView* view = held_view(entry->key); view != nullptr) {
                note_adopted_status(*view, *event.status);
                changed = true;
            }
            continue;
        }

        // New, or a Changed for one a full rack passed over, which is taken
        // in now if there is room. With none it is passed over again, quietly:
        // the rack note is the operator's, and a busy trunk would otherwise
        // write over it on every call. The stranded count still knows it is
        // the plugin's, through plugin_vrx_ids_.
        std::string owner =
            event.owner_name.empty() ? event.status->owner_name : event.owner_name;
        // Another session's carries no name, and it is this operator's
        // receiver, so it reads like one this window made.
        if (owner.empty() && event.owner == rpc::VrxOwnerKind::OtherSession) {
            owner = "RX";
        }
        const auto key = rack_.add_adopted(owner, event.vrx);
        if (!key) {
            continue;
        }
        HeldView view;
        note_adopted_status(view, *event.status);
        held_views_.emplace_back(*key, view);

        RackOp op;
        op.kind = RackOp::Kind::AdoptHeld;
        op.key = *key;
        op.params = event.status->params;
        op.engine_id = vrx;
        op.generation = one.generation;
        post_rack_op(std::move(op));
        membership = true;
    }

    // Audio follows on its own: post_audio_wants wants every heard entry, and
    // the supervisor resolves an adopted key through held_ like any other.
    if (membership) {
        post_audio_wants();
    }
    if (membership || changed) {
        emit rackChanged();
    }
}

void EngineLink::drop_adopted_entry(std::uint64_t key, bool forget)
{
    const RackEntry* entry = rack_.find(key);
    if (entry == nullptr || !entry->adopted) {
        return;
    }
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    recently_adopted_.remember(entry->engine_id,
                               ReceiverAttribution{entry->slot, rack_entry_label(*entry)},
                               static_cast<std::int64_t>(now_ms));

    // On the pane: out the way an ordinary removal goes, so focus steps to
    // the entry that took its place or the pane clears. The remove that path
    // sends finds nothing on the engine, which has already removed it, and
    // ids are not reused on one engine, so it cannot hit another receiver.
    if (key == pane_key_) {
        removeReceiver();
        return;
    }
    static_cast<void>(rack_.remove(key));
    std::erase_if(held_views_, [key](const auto& held) { return held.first == key; });

    if (forget) {
        RackOp op;
        op.kind = RackOp::Kind::ForgetHeld;
        op.key = key;
        post_rack_op(std::move(op));
    }
}

void EngineLink::drop_adopted_receivers()
{
    // The pane on one of them is cleared first: its receiver was on the
    // engine that went, and the replay brings it back as a new entry.
    if (const RackEntry* pane = rack_.find(pane_key_); pane != nullptr && pane->adopted) {
        clear_pane();
        pane_key_ = 0;
    }
    const std::vector<RackEntry> gone = rack_.drop_adopted();
    for (const RackEntry& entry : gone) {
        std::erase_if(held_views_,
                      [key = entry.key](const auto& held) { return held.first == key; });
    }
    plugin_vrx_ids_.clear();
    recently_adopted_.clear();
    if (!gone.empty()) {
        post_audio_wants();
    }
}

}  // namespace revenant::ui
