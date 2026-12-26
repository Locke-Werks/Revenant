#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/tuning/part.h"

namespace revenant::gateway::fixtures {

void add_tuning(Cases& cases)
{
    Receiver tracked = example_receiver();
    tracked.aft = true;
    cases.valid("setAft", R"({"vrx":3,"on":true})", receiver_fields(tracked).str());
    Receiver fitted = example_receiver();
    fitted.auto_filter = true;
    // The one field of a receiver that may be absent, as it is above.
    fitted.params.bandwidth = 400'000;
    fitted.placement.bandwidth_clamped = true;
    fitted.placement.granted_low = -137'500;
    fitted.placement.granted_high = 137'500;
    fitted.placement.clamp_reason =
        "400000 Hz was asked for and one channel carries 275000 Hz here.";
    cases.valid("setAutoFilter", R"({"vrx":3,"on":true})", receiver_fields(fitted).str());

    cases.invalid("setAft without on", "setAft", R"({"vrx":3})");
    cases.invalid("setAft with on as a number", "setAft", R"({"vrx":3,"on":1})");
    cases.invalid("setAft with vrx 0", "setAft", R"({"vrx":0,"on":true})");
    cases.invalid("setAutoFilter without vrx", "setAutoFilter", R"({"on":true})");
    cases.invalid("setAutoFilter with vrx as text", "setAutoFilter", R"({"vrx":"3","on":true})");

    cases.event("aft correcting", aft_event(3, ui::AftState::Correcting, -140.0));
    cases.event("aft without an estimate", aft_event(3, ui::AftState::NoSignal, std::nullopt));
    cases.event("autoFilter", auto_filter_event(3, ui::AutoFilterOutcome::Fitted,
                                                {-90'000, 90'000}, {-74'200, 74'200}));
}

}  // namespace revenant::gateway::fixtures
