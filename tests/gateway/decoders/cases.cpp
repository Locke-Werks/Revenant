#include <format>

#include "tests/gateway/support/cases.h"
#include "tools/gateway/parts/decoders/part.h"

namespace revenant::gateway::fixtures {

void add_decoders(Cases& cases)
{
    rpc::DecoderInfo pocsag;
    pocsag.name = "pocsag";
    pocsag.input = rpc::DecoderInput::RealAudio;
    pocsag.description = "POCSAG pages at 512, 1200 and 2400 baud";
    pocsag.modes = {"nfm"};
    rpc::DecoderInfo ble;
    ble.name = "ble37";
    ble.description = "Bluetooth LE advertising on channel 37, 2402 MHz";
    ble.modes = {"raw", "p25p1", "dstar", "tetra", "dmr"};
    cases.valid("listDecoders", "{}",
                decoders_json({pocsag, ble}, std::vector<std::string>{"p25p1", "dmr"}));
    // An engine that does not say which voices can be heard.
    cases.valid("listDecoders", "{}", decoders_json({pocsag}, std::nullopt));

    cases.valid("setDecoders", R"({"vrx":3,"names":["pocsag","ax25"]})",
                set_decoders_json(3, {"pocsag", "ax25"}));
    cases.valid("setDecoders", R"({"vrx":3,"names":[]})", set_decoders_json(3, {}));
    cases.invalid("setDecoders without a receiver", "setDecoders", R"({"names":[]})");
    cases.invalid("setDecoders without names", "setDecoders", R"({"vrx":3})");
    cases.invalid("setDecoders with an empty name", "setDecoders", R"({"vrx":3,"names":[""]})");
    cases.invalid("setDecoders with a number for a name", "setDecoders",
                  R"({"vrx":3,"names":[7]})");
    cases.invalid("setDecoders with a name too long", "setDecoders",
                  std::format(R"({{"vrx":3,"names":["{}"]}})",
                              std::string(kMostDecoderNameBytes + 1, 'a')));

    const Tap tap{.decoder = "gps_l1ca", .tap = 1, .hz = 1'575'420'000, .rate_hz = 2'400'000};
    cases.valid("widebandDecode", R"({"decoder":"gps_l1ca","on":true})", wideband_json(tap));
    cases.valid("widebandDecode", R"({"decoder":"gps_l1ca","on":true,"hz":1575420000})",
                wideband_json(tap));
    cases.valid("widebandDecode", R"({"decoder":"gps_l1ca","on":false})",
                wideband_off_json("gps_l1ca"));
    cases.invalid("widebandDecode without a decoder", "widebandDecode", R"({"on":true})");
    cases.invalid("widebandDecode with an empty decoder", "widebandDecode",
                  R"({"decoder":"","on":true})");
    cases.invalid("widebandDecode without on", "widebandDecode", R"({"decoder":"gps_l1ca"})");
    cases.invalid("widebandDecode at no frequency", "widebandDecode",
                  R"({"decoder":"gps_l1ca","on":true,"hz":0})");

    rpc::DecodedMessage page;
    page.decoder = "pocsag";
    page.kind = "page";
    page.start_sample = 4'800'000;
    page.end_sample = 4'800'480;
    page.sample_rate = 48'000;
    page.text = "1234567 TEST PAGE";
    page.sequence = 12;
    page.fields = {{"address", std::int64_t{1'234'567}},
                   {"level", -21.5},
                   {"numeric", false},
                   {"message", std::string("TEST PAGE")},
                   {"data", std::vector<std::uint8_t>{0x0A, 0xFF}},
                   {"beyond_exact", std::int64_t{9'007'199'254'740'993}}};
    cases.event("decoded from a receiver", decoded_event(3, 0, page, kNoonNs, 2));

    rpc::DecodedMessage status;
    status.decoder = "gps_l1ca";
    status.kind = "status";
    status.end_sample = 2'400'000;
    status.sample_rate = 2'400'000;
    status.text = "PRN 7 44.1 dB-Hz";
    status.fields = {{"prn", std::int64_t{7}}, {"cn0_db_hz", 44.1}};
    cases.event("decoded on the whole band", decoded_event(0, 1, status, kNoonNs, 0));

    // The least that is cut: one field more than are sent.
    rpc::DecodedMessage longer = status;
    longer.fields.assign(kMostFields + 1, {"n", std::int64_t{1}});
    cases.event("decoded and cut short", decoded_event(0, 1, longer, kNoonNs, 0));

    cases.event("wideband",wideband_event({tap}));
    cases.event("wideband with none", wideband_event({}));
    cases.event("widebandEnded",
                wideband_ended_event(tap, "The radio it was reading was closed or changed."));
}

}  // namespace revenant::gateway::fixtures
