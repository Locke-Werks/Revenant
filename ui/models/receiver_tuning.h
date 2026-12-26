// What stands between a receiver's passband frames and the two loops that act
// on them: automatic frequency tracking (models/aft.h) and the auto filter
// (models/auto_filter.h). Those headers hold the rules; this one builds what
// they measure from a frame and a receiver, and holds the state around them:
// which receiver the measurements came from, when a fit is due, and what ends
// one.
//
// Two programs drive receivers with it. The desktop, in models/aft_link.cpp and
// models/auto_filter_link.cpp, and the gateway for paired clients, in
// tools/gateway/parts/tuning/. Neither does any of this arithmetic itself, so
// both track and fit alike.
//
// Nothing here changes a receiver. Each call returns what to do and the caller
// does it.
//
// This header holds no Qt; ui/tests links it.

#pragma once

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/rpc/types.h"
#include "models/aft.h"
#include "models/auto_filter.h"

namespace revenant::ui {

// The narrowest passband a drag will produce, in hertz.
//
// A display-side stop and not the engine's floor, which the engine does not
// publish and could not: the real limit is wherever design_fine_taps and the
// tap cap refuse, and that depends on the channel rate, so there is no
// constant a client can hold. Fifty hertz is narrower than any filter a
// receiver ships and wide enough that the engine builds it on every grid
// this project uses, so the drag stops somewhere honest rather than handing
// the operator a refusal they cannot act on.
//
// The alternative, letting the drag go narrower and showing the engine's
// refusal, is more truthful and feels broken: the handle keeps moving and
// nothing happens.
inline constexpr int kMinPassbandWidthHz = 50;

// The receiver, as the loops need it.
struct TunedReceiver {
    // As core/engine/vrx.h spells it.
    std::string_view mode;

    // Absolute hertz, as last asked for.
    double centre_hz = 0.0;

    // The engine has said the receiver is at that centre.
    bool confirmed = true;

    // The edges asked for and the edges granted, in hertz from the centre.
    // Both zero while nothing has said.
    int low_hz = 0;
    int high_hz = 0;
    int granted_low_hz = 0;
    int granted_high_hz = 0;

    // How far either edge may reach; zero while the engine has not said.
    int edge_limit_hz = 0;

    // The occupied width of the detection it was tuned onto, or zero.
    double detection_width_hz = 0.0;

    // The operator has an edge or the band under the pointer.
    bool dragging = false;
};

// A frame's own axis in absolute hertz, from its outer edges.
struct PassbandAxis {
    double low_hz = 0.0;
    double high_hz = 0.0;
    double bin_hz = 0.0;

    // How long one analysis window is.
    double window_s = 0.0;

    // Bin centres sit half a bin in from the outer edges.
    [[nodiscard]] double first_bin_hz() const { return low_hz + 0.5 * bin_hz; }
};

[[nodiscard]] inline PassbandAxis passband_axis(const rpc::PassbandGeometry& geometry,
                                                double source_centre_hz)
{
    PassbandAxis axis;

    // The geometry's bin width, which is the display rate over the transform,
    // rather than anything derived from the receiver's demodulation rate.
    axis.bin_hz = geometry.bin_width.hertz();
    axis.window_s = geometry.rate == 0 ? 0.0
                                       : static_cast<double>(geometry.transform) /
                                             static_cast<double>(geometry.rate);
    if (geometry.enabled()) {
        const double zero = source_centre_hz + geometry.bin_zero.hertz();
        axis.low_hz = zero - 0.5 * axis.bin_hz;
        axis.high_hz = zero + (static_cast<double>(geometry.bins) - 0.5) * axis.bin_hz;
    }
    return axis;
}

// The result points into the frame's bins.
[[nodiscard]] inline AftFrame aft_frame(const rpc::PassbandFrame& frame, const PassbandAxis& axis,
                                        const TunedReceiver& receiver)
{
    AftFrame out;
    out.power_db = frame.power_db;
    out.first_bin_hz = axis.first_bin_hz();
    out.bin_hz = axis.bin_hz;

    // The frame's own percentile, not the smoothed floor: see models/aft.h.
    out.percentile_low_db = frame.percentile_low_db;
    out.window_s = axis.window_s;

    // The filter the engine granted, which is what the audio passes. Before
    // the first grant the edges asked for, and with neither the whole frame.
    int low = receiver.granted_low_hz;
    int high = receiver.granted_high_hz;
    if (high <= low) {
        low = receiver.low_hz;
        high = receiver.high_hz;
    }
    if (high > low) {
        out.search_low_hz = receiver.centre_hz + static_cast<double>(low);
        out.search_high_hz = receiver.centre_hz + static_cast<double>(high);
    } else {
        out.search_low_hz = axis.low_hz;
        out.search_high_hz = axis.high_hz;
    }
    return out;
}

// Automatic frequency tracking on one receiver at a time.
class AftDriver {
public:
    [[nodiscard]] bool enabled() const { return loop_.enabled(); }
    [[nodiscard]] const AftStep& last() const { return last_; }

    // Whether that changed anything.
    bool set_enabled(bool on)
    {
        if (on == loop_.enabled()) {
            return false;
        }
        loop_.set_enabled(on);
        last_ = {};
        last_.state = on ? AftState::NoSignal : AftState::Off;
        return true;
    }

    // The operator tuned, changed the mode or touched the filter: the loop
    // holds, then reacquires from wherever the receiver was left.
    void operator_tuned(double now_s)
    {
        if (!loop_.enabled()) {
            return;
        }
        loop_.operator_tuned(now_s);
        last_ = {};
        last_.state = AftState::Yielding;
    }

    // The engine's numbers start again, so the next frame's receiver is another
    // one whatever its number.
    void engine_gone()
    {
        vrx_ = 0;
        loop_.forget();
    }

    struct Result {
        // What last() says differs from before, to the hertz.
        bool changed = false;

        // Where to put the receiver's centre, in absolute hertz.
        std::optional<double> move_to_hz;
    };
    [[nodiscard]] Result take(const rpc::PassbandFrame& frame, double source_centre_hz,
                              const TunedReceiver& receiver, double now_s)
    {
        Result out;
        if (!loop_.enabled() || frame.power_db.empty()) {
            return out;
        }

        // A rebuilt receiver has another number and starts the loop afresh.
        if (frame.vrx != vrx_) {
            vrx_ = frame.vrx;
            loop_.forget();
        }
        const PassbandAxis axis = passband_axis(frame.geometry, source_centre_hz);
        const AftStep step = loop_.step(now_s, receiver.centre_hz, aft_rule_for(receiver.mode),
                                        aft_frame(frame, axis, receiver));

        // Compared to the hertz, so a readout of the error is not repainted for
        // the measurement's own sub-hertz jitter thirty times a second.
        out.changed = step.state != last_.state || step.have_error != last_.have_error ||
                      std::lround(step.error_hz) != std::lround(last_.error_hz);
        last_ = step;
        if (step.move) {
            out.move_to_hz = step.centre_hz;
        }
        return out;
    }

private:
    AftLoop loop_;
    AftStep last_;
    std::uint64_t vrx_ = 0;
};

// The auto filter on one receiver at a time.
//
// WHEN A FIT IS DUE. A click-to-tune on a detection, and switching the toggle
// on. Nothing else arms it: a filter that refitted itself on every retune or
// every frame would be a second operator on the handles. Any tuning by hand
// while one is due drops it, and so does touching the filter: the operator's
// own hand always wins, and the fit is not held over to land after the drag.
class AutoFilterDriver {
public:
    [[nodiscard]] bool enabled() const { return enabled_; }
    [[nodiscard]] bool due() const { return due_; }
    [[nodiscard]] const AutoFilterFit& last() const { return last_; }
    [[nodiscard]] std::string label(std::string_view mode) const
    {
        return auto_filter_label(enabled_, due_, last_, mode);
    }

    // Whether that changed anything.
    bool set_enabled(bool on)
    {
        if (on == enabled_) {
            return false;
        }
        enabled_ = on;
        last_ = {};
        due_ = false;
        average_.reset();
        if (on) {
            // Switching it on is asking for a fit to the receiver as it stands.
            static_cast<void>(arm());
        }
        return true;
    }

    // Tuned onto a detection. A click on a labelled one fits once whether or
    // not the toggle is on: the owner's request of 2026-09-23 is that a label
    // sets the receiver, filter included, and this is the one fit the client
    // has. The toggle still decides for every other click. See
    // models/label_tune.h. Whether a fit is now due.
    bool arm(bool labelled = false)
    {
        if (!enabled_ && !labelled) {
            return false;
        }
        due_ = true;
        average_.reset();
        return true;
    }

    // The operator did something else with the receiver: Dragging when it was
    // the filter, Idle when it was the frequency or the mode, or when the
    // receiver went. The edges are those asked for. Whether last() or due()
    // changed.
    bool cancel(AutoFilterOutcome why, int low_hz, int high_hz)
    {
        if (!due_) {
            // Nothing measuring. The last fit's result still goes when the
            // receiver is somewhere new, or it is read as a statement about the
            // signal the receiver is on now: seen live as "fitted nfm" over a
            // filter that was an AM fit on another station.
            if (why == AutoFilterOutcome::Idle && last_.outcome != AutoFilterOutcome::Idle) {
                last_ = {};
                return true;
            }
            return false;
        }
        due_ = false;
        average_.reset();
        last_ = {};
        last_.outcome = why;
        last_.low_hz = low_hz;
        last_.high_hz = high_hz;
        return true;
    }

    // What was measured no longer applies, and a fit that is due stays due:
    // the receiver was moved by something other than the operator, or the
    // engine is another one.
    void measure_again()
    {
        vrx_ = 0;
        average_.reset();
    }

    struct Result {
        // last() or due() is not what it was.
        bool changed = false;

        // The edges to give the receiver, in hertz from its centre.
        std::optional<AutoFilterFit> apply;
    };
    [[nodiscard]] Result take(const rpc::PassbandFrame& frame, double source_centre_hz,
                              const TunedReceiver& receiver, double now_s)
    {
        Result out;
        if (!due_) {
            return out;
        }
        if (receiver.dragging) {
            out.changed =
                cancel(AutoFilterOutcome::Dragging, receiver.low_hz, receiver.high_hz);
            return out;
        }

        // Not until the engine has said the receiver is where this client put
        // it. Frames measured around the old centre can still be arriving for a
        // block or two after a retune, and a fit read off them would put the
        // filter where the signal was relative to a centre the receiver has
        // left.
        if (frame.power_db.empty() || !receiver.confirmed) {
            return out;
        }
        if (frame.vrx != vrx_) {
            vrx_ = frame.vrx;
            average_.reset();
        }
        const PassbandAxis axis = passband_axis(frame.geometry, source_centre_hz);
        average_.add(frame.power_db, axis.first_bin_hz(), axis.bin_hz, frame.percentile_low_db,
                     axis.window_s, now_s);

        const AutoFilterSettings settings;
        if (!average_.ready(settings)) {
            return out;
        }
        const std::vector<float> averaged = average_.power_db();
        AutoFilterInput in;
        in.rule = auto_filter_rule_for(receiver.mode);
        in.power_db = averaged;
        in.first_bin_hz = average_.first_bin_hz();
        in.bin_hz = average_.bin_hz();
        in.noise_db = average_.noise_db();
        in.centre_hz = receiver.centre_hz;
        in.low_hz = receiver.low_hz;
        in.high_hz = receiver.high_hz;
        in.detection_width_hz = receiver.detection_width_hz;
        in.edge_limit_hz = receiver.edge_limit_hz;
        in.min_width_hz = kMinPassbandWidthHz;

        const AutoFilterFit fit = fit_auto_filter(in, settings);
        if (fit.outcome == AutoFilterOutcome::Waiting) {
            // The edge limit or the mode's default has not come back yet. Still
            // due, and the average keeps growing meanwhile.
            return out;
        }
        due_ = false;
        average_.reset();
        last_ = fit;
        out.changed = true;
        if (fit.outcome == AutoFilterOutcome::Fitted) {
            out.apply = fit;
        }
        return out;
    }

private:
    bool enabled_ = false;
    bool due_ = false;
    AutoFilterAverage average_;
    AutoFilterFit last_{};
    std::uint64_t vrx_ = 0;
};

}  // namespace revenant::ui
