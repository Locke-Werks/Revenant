// EngineLink's side of the auto filter: feeding it passband frames while a fit
// is due, and applying the fit once. The rules are in models/auto_filter.h, and
// when a fit is due and what drops it in models/receiver_tuning.h; this file is
// plumbing.

#include "models/engine_link.h"

#include <string>

namespace revenant::ui {

namespace {

[[nodiscard]] double seconds(const QElapsedTimer& clock)
{
    return static_cast<double>(clock.elapsed()) / 1000.0;
}

}  // namespace

void EngineLink::setAutoFilterEnabled(bool on)
{
    if (auto_filter_.set_enabled(on)) {
        emit autoFilterChanged();
    }
}

bool EngineLink::autoFilterOffered() const
{
    return auto_filter_rule_for(receiverDemod().toStdString()) != AutoFilterRule::None;
}

QString EngineLink::autoFilterState() const
{
    return QString::fromStdString(auto_filter_.label(receiverDemod().toStdString()));
}

void EngineLink::arm_auto_filter(bool labelled)
{
    if (auto_filter_.arm(labelled)) {
        emit autoFilterChanged();
    }
}

void EngineLink::cancel_auto_filter(AutoFilterOutcome why)
{
    if (auto_filter_.cancel(why, receiverPassbandLow(), receiverPassbandHigh())) {
        emit autoFilterChanged();
    }
}

void EngineLink::run_auto_filter()
{
    if (!auto_filter_.due() || receiver_id_ == 0) {
        return;
    }
    const std::string mode = receiverDemod().toStdString();
    const AutoFilterDriver::Result result =
        auto_filter_.take(passband_display_, static_cast<double>(info_.source_center),
                          tuned_receiver(mode), seconds(scroll_clock_));
    if (result.apply) {
        const int from_low = receiverPassbandLow();
        const int from_high = receiverPassbandHigh();

        // Written straight into the request rather than through
        // setReceiverPassband, for two reasons. That method is the operator's
        // hand: it holds AFT and marks the edges as touched, which would make
        // a later change of mode keep a fit made for the old one. And the fit
        // is already clamped to the same limits it applies.
        wanted_.passband_low = result.apply->low_hz;
        wanted_.passband_high = result.apply->high_hz;
        wanted_.bandwidth = 0;
        emit autoFilterFitted(from_low, from_high);
        post_receiver_request(false);
    }
    if (result.changed) {
        emit autoFilterChanged();
    }
}

}  // namespace revenant::ui
