// EngineLink's side of automatic frequency tracking: feeding the loop one
// passband frame at a time, and moving the receiver when it says to. The rules
// are in models/aft.h and what a frame means to them in
// models/receiver_tuning.h; this file is plumbing.

#include "models/engine_link.h"

#include <string>
#include <string_view>

namespace revenant::ui {

namespace {

[[nodiscard]] double seconds(const QElapsedTimer& clock)
{
    return static_cast<double>(clock.elapsed()) / 1000.0;
}

}  // namespace

void EngineLink::setAftEnabled(bool on)
{
    if (aft_.set_enabled(on)) {
        emit aftChanged();
    }
}

bool EngineLink::aftOffered() const
{
    return aft_rule_for(receiverDemod().toStdString()) != AftRule::Hold;
}

QString EngineLink::aftState() const
{
    const std::string_view label = aft_state_label(aft_.last().state);
    return QString::fromUtf8(label.data(), static_cast<qsizetype>(label.size()));
}

void EngineLink::aft_yield()
{
    // Emitted even when off: a change of mode arrives here too, and
    // aftOffered follows the mode.
    aft_.operator_tuned(seconds(scroll_clock_));
    emit aftChanged();
}

TunedReceiver EngineLink::tuned_receiver(std::string_view mode) const
{
    TunedReceiver out;
    out.mode = mode;
    out.centre_hz = receiverCenterHz();
    out.confirmed = receiver_status_.params.center == wanted_.center;
    out.low_hz = receiverPassbandLow();
    out.high_hz = receiverPassbandHigh();
    out.granted_low_hz = receiverGrantedLow();
    out.granted_high_hz = receiverGrantedHigh();
    out.edge_limit_hz = receiver_edge_limit_;
    out.detection_width_hz = tuned_detection_bandwidth_;
    out.dragging = dragging_;
    return out;
}

void EngineLink::run_aft()
{
    if (!aft_.enabled()) {
        return;
    }
    const std::string mode = receiverDemod().toStdString();
    const AftDriver::Result result =
        aft_.take(passband_display_, static_cast<double>(info_.source_center),
                  tuned_receiver(mode), seconds(scroll_clock_));
    if (result.move_to_hz) {
        moveReceiverCentre(*result.move_to_hz);
    }
    if (result.changed) {
        emit aftChanged();
    }
}

}  // namespace revenant::ui
