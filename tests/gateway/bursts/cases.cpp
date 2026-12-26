#include "tests/gateway/support/cases.h"
#include "tools/gateway/parts/bursts/part.h"

namespace revenant::gateway::fixtures {

void add_bursts(Cases& cases)
{
    ui::Burst call;
    call.id = 41;
    call.center_hz = 100'312'500;
    call.bandwidth_hz = 12'500;
    call.start_ns = kNoonNs - 9 * ui::kBurstSecondNs;
    call.end_ns = kNoonNs - 4 * ui::kBurstSecondNs;
    call.open = false;
    call.mode = "p25p1";
    call.peak_snr_db = 21.4;
    ui::BurstAttachment header;
    header.kind = ui::BurstAttachmentKind::Decoded;
    header.origin = "p25p1";
    header.text = "p25p1: talkgroup 1201 from 70015";
    header.ids = {"talkgroup=1201", "source=70015"};
    call.attachments.push_back(header);

    ui::Burst carrier;
    carrier.id = 42;
    carrier.center_hz = 99'500'000;
    carrier.bandwidth_hz = 180'000;
    carrier.start_ns = kNoonNs;
    carrier.end_ns = kNoonNs;
    carrier.mode = "wfm";
    carrier.peak_snr_db = 38.0;

    cases.valid("clearBursts", "{}");
    cases.event("bursts", bursts_event({burst_json(carrier), burst_json(call)}));
    cases.event("bursts empty", bursts_event({}));

    ui::BurstAttachment said;
    said.kind = ui::BurstAttachmentKind::Transcript;
    said.origin = "p25p1";
    said.text = "Engine four is on scene.";
    call.attachments.push_back(said);
    cases.event("bursts change", bursts_change_event({burst_json(call)}, {}, 2));
    cases.event("bursts change with a row gone",
                bursts_change_event({burst_json(carrier)}, {17}, 2));
}

}  // namespace revenant::gateway::fixtures
