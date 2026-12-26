#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/library/capture.h"
#include "tools/gateway/parts/library/recordings.h"

namespace revenant::gateway::fixtures {

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

[[nodiscard]] std::string recordings()
{
    RecordingItem opens;
    opens.uri = "file:///C:/recordings/harbour.sigmf-meta?pace=1";
    opens.name = "harbour.sigmf-meta";
    opens.bytes = 288'000'000;
    opens.center_hz = 162'000'000;
    opens.rate = 2'400'000;
    opens.format = "cu8";
    opens.duration_ns = 60 * kSecond;
    opens.notes = {"2 capture segments, all at one centre, played as one stream"};
    RecordingItem refused;
    refused.name = "evening.wav";
    refused.bytes = 38'400'000;
    refused.rate = 96'000;
    refused.format = "cs16";
    refused.duration_ns = 100 * kSecond;
    refused.refusal = "this recording states no centre frequency: type the one it was tuned to";
    refused.needs = {"centerHz"};
    refused.file = "file:///C:/recordings/evening.wav";
    RecordingList list;
    list.folder = "C:/recordings";
    list.items = {opens, refused};
    list.recent = {opens};
    return recordings_json(list);
}

[[nodiscard]] std::string catalog()
{
    rpc::CaptureSegment one;
    one.start_ns = kNoonNs;
    one.duration_ns = 50 * kSecond;
    one.center_hz = 162'000'000;
    one.sample_rate = 2'400'000;
    one.bytes = 240'012'288;
    one.annotations = 14;
    rpc::CaptureSegment two = one;
    two.start_ns = kNoonNs + 51 * kSecond;
    rpc::CaptureCatalog out;
    out.segments = {one, two};
    out.gaps = {{.stream_epoch = 1,
                 .from_ns = kNoonNs + 50 * kSecond,
                 .to_ns = kNoonNs + 51 * kSecond,
                 .samples = 2'400'000}};
    out.captured_ns = 100 * kSecond;
    out.bytes = 480'024'576;
    out.root_bytes = 53'000'000'000;
    out.in_progress = 1;
    return catalog_json(out);
}

[[nodiscard]] std::string search()
{
    rpc::CaptureHit hit;
    hit.start_ns = kNoonNs + 10 * kSecond;
    hit.end_ns = kNoonNs + 12 * kSecond;
    hit.freq_lower_hz = 162'012'500;
    hit.freq_upper_hz = 162'037'500;
    hit.confidence = 0.97;
    hit.snr_db = 21.5;
    hit.decoder = "ais";
    hit.decoded = {{"mmsi", "123456789"}};
    hit.replay_uri = "capture:///C:/capture?from=1767268807000000000&to=1767268814000000000&pace=1";
    rpc::CaptureSearchResult out;
    out.hits = {hit};
    out.matched = 1;
    return search_json(out, kMostHits);
}

[[nodiscard]] std::string settings(bool on, bool restart)
{
    launch::CaptureChoice choice;
    choice.enabled = on;
    choice.folder = L"C:\\capture";
    choice.retain = "50G";
    choice.max_age = "7d";
    return capture_settings_json(choice, restart);
}

}  // namespace

void add_library(Cases& cases)
{
    cases.valid("listRecordings", "{}", recordings());
    cases.valid("listRecordings", R"({"filter":"harbour"})", recordings());
    cases.invalid("listRecordings-long-filter", "listRecordings",
                  R"({"filter":")" + std::string(129, 'a') + R"("})");

    cases.valid("captureCatalog", "{}", catalog());
    cases.valid("captureCatalog",
                R"({"fromNs":"1767268800000000000","toNs":"1767272400000000000"})", catalog());
    cases.invalid("captureCatalog-backwards", "captureCatalog",
                  R"({"fromNs":"1767272400000000000","toNs":"1767268800000000000"})");
    cases.invalid("captureCatalog-number", "captureCatalog", R"({"fromNs":1767268800})");

    cases.valid(
        "captureSearch",
        R"({"fromNs":"1767268800000000000","lowHz":161900000,"highHz":162100000,"minConfidence":0.5,)"
        R"("minSnrDb":6,"minDurationNs":"1000000000","decoder":"ais",)"
        R"("decoded":[{"key":"mmsi","value":"123456789"}],"limit":100})",
        search());
    cases.invalid("captureSearch-limit", "captureSearch", R"({"limit":501})");
    cases.invalid("captureSearch-band", "captureSearch", R"({"lowHz":162100000,"highHz":161900000})");
    cases.invalid("captureSearch-decoded", "captureSearch", R"({"decoded":[{"key":"mmsi"}]})");

    cases.valid("captureOccupancy",
                R"({"fromNs":"1767268800000000000","toNs":"1767268920000000000",)"
                R"("bucketNs":"60000000000","lowHz":161900000,"highHz":162100000})",
                occupancy_json({{kNoonNs, kNoonNs + 60 * kSecond, 0.25, 1.0, 3},
                                {kNoonNs + 60 * kSecond, kNoonNs + 120 * kSecond, 0.0, 0.5, 0}}));
    cases.invalid("captureOccupancy-buckets", "captureOccupancy",
                  R"({"fromNs":"1767268800000000000","toNs":"1767268920000000000",)"
                  R"("bucketNs":"1000000","lowHz":161900000,"highHz":162100000})");

    cases.valid("captureSettings", "{}", settings(false, false));
    cases.valid("captureSettings",
                R"({"on":true,"retainBytes":"53687091200","maxAgeSeconds":604800})",
                settings(true, true));
    cases.invalid("captureSettings-retain", "captureSettings", R"({"retainBytes":"1048576"})");
    cases.invalid("captureSettings-age", "captureSettings", R"({"maxAgeSeconds":5})");
}

}  // namespace revenant::gateway::fixtures
