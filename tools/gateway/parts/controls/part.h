// Noise, calibration, detection thresholds, pace and loop.

#pragma once

#include <memory>
#include <span>
#include <string>

#include "core/rpc/types.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> controls_operations();
[[nodiscard]] std::unique_ptr<Part> make_controls();

// The replies and the event, for the published examples too.
[[nodiscard]] std::string pace_json(double pace);
[[nodiscard]] std::string loop_json(bool on);

[[nodiscard]] JsonObject calibration_fields(const rpc::Calibration& calibration);
[[nodiscard]] std::string calibration_event(const rpc::Calibration& calibration);

struct RadioNoise {
    bool impulse = true;
    bool comb = true;
    bool spur = true;
};
[[nodiscard]] std::string radio_noise_json(const RadioNoise& noise);

struct DetectionBars {
    double min_confidence = 0.0;
    double min_margin = 0.0;
    double threshold_db = 0.0;
    // Whether any of them is this radio's own.
    bool of_radio = false;
};
[[nodiscard]] std::string detection_json(const DetectionBars& bars);

}  // namespace revenant::gateway
