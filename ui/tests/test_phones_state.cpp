// models/phones_state.h: the Phones and tablets page's half of the gateway's
// pipe, and what it says.
//
// The lines here are written from tools/gateway/admin_wire.h and not taken
// from the gateway, so the two sides are each held to the contract. Names and
// addresses are invented, the addresses from the documentation ranges.

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "models/json_lite.h"
#include "models/phones_state.h"

using namespace revenant::ui;

namespace {

constexpr std::int64_t kMinute = 60'000;
constexpr std::int64_t kHour = 60 * kMinute;
constexpr std::int64_t kDay = 24 * kHour;

// The id of a request line, which a reply has to carry.
[[nodiscard]] std::string id_of(const std::string& line)
{
    const auto parsed = json::parse(line);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->find("id") != nullptr);
    return parsed->find("id")->text;
}

[[nodiscard]] std::string op_of(const std::string& line)
{
    const auto parsed = json::parse(line);
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->find("op") != nullptr);
    return parsed->find("op")->text;
}

[[nodiscard]] std::string ok(const std::string& request, const std::string& result)
{
    return R"({"id":)" + id_of(request) + R"(,"ok":true,"result":)" + result + "}";
}

[[nodiscard]] std::string refused(const std::string& request, const std::string& error)
{
    return R"({"id":)" + id_of(request) + R"(,"ok":false,"error":")" + error + R"("})";
}

constexpr const char* kCode =
    R"({"url":"https://example.invalid/pair#one-time","expiresInMs":120000,"hosts":[]})";

[[nodiscard]] PhonesState showing()
{
    PhonesState state;
    const std::string start = state.start_pairing();
    REQUIRE(state.take(ok(start, kCode), 1'000));
    REQUIRE(state.pairing().view == PairingView::Showing);
    return state;
}

[[nodiscard]] GatewayStatus healthy()
{
    GatewayStatus status;
    status.listening = {{"192.0.2.10", "lan"}};
    status.lan_rule = true;
    return status;
}

}  // namespace

TEST_CASE("lines come out whole however the bytes arrive", "[phones]")
{
    PipeLines lines;
    std::vector<std::string> out;
    REQUIRE(lines.feed("{\"a\"", out));
    CHECK(out.empty());
    REQUIRE(lines.feed(":1}\n{\"b\":2}\n{\"c", out));
    CHECK(out == std::vector<std::string>{"{\"a\":1}", "{\"b\":2}"});
    REQUIRE(lines.feed("\":3}\n", out));
    CHECK(out.back() == "{\"c\":3}");
}

TEST_CASE("a line past the limit ends the connection", "[phones]")
{
    PipeLines lines(8);
    std::vector<std::string> out;
    CHECK(lines.feed("12345678\n", out));
    CHECK(out.size() == 1);
    CHECK_FALSE(lines.feed("123456789", out));

    PipeLines pieces(8);
    CHECK(pieces.feed("12345", out));
    CHECK_FALSE(pieces.feed("6789\n", out));
}

TEST_CASE("a devices event fills the list", "[phones]")
{
    PhonesState state;
    REQUIRE(state.take(
        R"({"event":"devices","items":[)"
        R"({"id":"a1","name":"Kitchen tablet","pairedMs":1700000000000,"lastSeenMs":1700000060000,)"
        R"("network":"lan","address":"192.0.2.21","connected":true,"controlling":true},)"
        R"({"id":"b2","name":"Field phone","pairedMs":1700000000000,"lastSeenMs":null,)"
        R"("network":null,"address":null,"connected":false,"controlling":false},)"
        R"({"name":"no id"}]})",
        0));
    REQUIRE(state.devices().size() == 2);
    CHECK(state.devices()[0].name == "Kitchen tablet");
    CHECK(state.devices()[0].network == "lan");
    CHECK(state.devices()[0].connected);
    CHECK(state.devices()[0].controlling);
    CHECK(state.devices()[0].last_seen_ms == 1'700'000'060'000);
    CHECK_FALSE(state.devices()[1].last_seen_ms.has_value());
    CHECK(state.devices()[1].address.empty());
}

TEST_CASE("status is read from its reply and from its event", "[phones]")
{
    const std::string body =
        R"({"version":"1","pid":7,"port":17702,"computer":"desk",)"
        R"("listening":[{"address":"192.0.2.10","network":"lan"},)"
        R"({"address":"198.51.100.4","network":"zerotier"}],)"
        R"("firewall":{"lan":true,"zerotier":false},"holder":null})";
    PhonesState state;
    REQUIRE(state.take(ok(state.ask_status(), body), 0));
    REQUIRE(state.status().has_value());
    CHECK(state.status()->listening.size() == 2);
    CHECK(state.status()->lan_rule);
    CHECK(state.status()->zerotier_rule == false);
    CHECK(listening_words(*state.status()) ==
          "Listening on 192.0.2.10 (local network), 198.51.100.4 (ZeroTier)");

    REQUIRE(state.take(R"({"event":"status","result":{"listening":[],)"
                       R"("firewall":{"lan":false,"zerotier":null,"error":"no access"}}})",
                       0));
    CHECK(state.status()->listening.empty());
    CHECK_FALSE(state.status()->zerotier_rule.has_value());
    CHECK(state.status()->firewall_error == "no access");
}

TEST_CASE("the further networks are read, asked for and checked", "[phones]")
{
    PhonesState state;
    REQUIRE(state.take(R"({"event":"status","result":{"listening":[],)"
                       R"("networks":["10.20.0.0/16","10.0.0.0/8 & calc","192.168.7.0/24"],)"
                       R"("firewall":{"lan":true,"zerotier":null,"networks":false}}})",
                       0));
    CHECK(state.status()->networks == std::vector<std::string>{"10.20.0.0/16", "192.168.7.0/24"});
    CHECK(state.status()->networks_rule == false);
    CHECK(firewall_arguments(*state.status()) == L"firewall add 10.20.0.0/16 192.168.7.0/24");
    CHECK(firewall_arguments(healthy()) == L"firewall add");

    CHECK(state.allow_network("203.0.113.0/24").empty());
    CHECK(state.network_problem().find("Only private networks") != std::string::npos);
    const std::string allow = state.allow_network(" 10.30.0.0/16 ");
    CHECK(op_of(allow) == "allowNetwork");
    CHECK(allow.find("\"10.30.0.0/16\"") != std::string::npos);
    CHECK(state.network_problem().empty());
    REQUIRE(state.take(refused(allow, "The list is full."), 0));
    CHECK(state.network_problem() == "The list is full.");
    CHECK(op_of(state.forget_network("10.20.0.0/16")) == "forgetNetwork");
    CHECK(state.network_problem().empty());
}

TEST_CASE("lines that mean nothing here change nothing", "[phones]")
{
    PhonesState state;
    for (const char* line : {"", "not json", "[]", "{}", R"({"event":"later"})",
                             R"({"id":99,"ok":true,"result":{}})", R"({"id":"x"})"}) {
        CAPTURE(line);
        CHECK_FALSE(state.take(line, 0));
    }
    CHECK_FALSE(state.status().has_value());
}

TEST_CASE("requests are one line and escape what they carry", "[phones]")
{
    PhonesState state;
    const std::string line = state.rename("a1", "Ana's \"big\"\ntablet");
    CHECK(line.find('\n') == std::string::npos);
    const auto parsed = json::parse(line);
    REQUIRE(parsed.has_value());
    CHECK(parsed->find("op")->text == "rename");
    CHECK(parsed->find("device")->text == "a1");
    CHECK(parsed->find("name")->text == "Ana's \"big\"\ntablet");
}

TEST_CASE("a pairing is shown, counted down and expired by the clock", "[phones]")
{
    PhonesState state = showing();
    CHECK(state.pairing().url == "https://example.invalid/pair#one-time");
    CHECK(state.pairing().deadline_ms == 121'000);
    CHECK_FALSE(state.tick(120'999));
    CHECK(state.tick(121'000));
    CHECK(state.pairing().view == PairingView::Expired);

    // The code is not kept past its use.
    CHECK(state.pairing().url.empty());
}

TEST_CASE("a device that pairs is named", "[phones]")
{
    PhonesState state = showing();
    REQUIRE(state.take(
        R"({"event":"pairing","state":"paired","device":{"id":"b2","name":"Field phone"}})", 0));
    CHECK(state.pairing().view == PairingView::Paired);
    CHECK(state.pairing().url.empty());
    CHECK(pairing_words(state.pairing()) ==
          "Field phone is paired. It can use this radio from now on.");
}

// The two clocks are a moment apart, and the gateway's decides. Rejects a page
// that says the code ran out about a device now in its own list.
TEST_CASE("paired still counts just after the clock here ran out", "[phones]")
{
    PhonesState state = showing();
    REQUIRE(state.tick(500'000));
    CHECK(state.take(
        R"({"event":"pairing","state":"paired","device":{"id":"b2","name":"Field phone"}})", 0));
    CHECK(state.pairing().view == PairingView::Paired);
}

TEST_CASE("each way a code ends is told apart", "[phones]")
{
    for (const auto& [word, view] : {std::pair{"expired", PairingView::Expired},
                                     std::pair{"cancelled", PairingView::Cancelled},
                                     std::pair{"tooManyTries", PairingView::TooManyTries}}) {
        CAPTURE(word);
        PhonesState state = showing();
        REQUIRE(state.take(std::string(R"({"event":"pairing","state":")") + word + R"("})", 0));
        CHECK(state.pairing().view == view);
        CHECK_FALSE(pairing_words(state.pairing()).empty());
        CHECK(state.pairing().url.empty());
    }
}

TEST_CASE("cancelling tells the gateway once, and its answer does not come back up", "[phones]")
{
    PhonesState state = showing();
    CHECK(op_of(state.cancel_pairing()) == "pairCancel");
    CHECK(state.pairing().view == PairingView::None);
    CHECK_FALSE(state.take(R"({"event":"pairing","state":"cancelled"})", 0));
    CHECK(state.pairing().view == PairingView::None);
    CHECK(state.cancel_pairing().empty());
}

// Rejects a late answer putting a code on a page that has moved on, which
// would show one nobody asked for.
TEST_CASE("a code that arrives after cancel is not shown", "[phones]")
{
    PhonesState state;
    const std::string first = state.start_pairing();
    CHECK_FALSE(state.cancel_pairing().empty());
    state.take(ok(first, kCode), 0);
    CHECK(state.pairing().view == PairingView::None);

    const std::string second = state.start_pairing();
    const std::string third = state.start_pairing();
    state.take(ok(second, kCode), 0);
    CHECK(state.pairing().view == PairingView::Starting);

    // The end of the one that was replaced is not the end of the new one.
    CHECK_FALSE(state.take(R"({"event":"pairing","state":"cancelled"})", 0));
    state.take(ok(third, kCode), 0);
    CHECK(state.pairing().view == PairingView::Showing);
}

TEST_CASE("a refused pairing gives the gateway's reason", "[phones]")
{
    PhonesState state;
    const std::string start = state.start_pairing();
    REQUIRE(state.take(refused(start, "There is no address to give out."), 0));
    CHECK(state.pairing().view == PairingView::Refused);
    CHECK(pairing_words(state.pairing()) == "There is no address to give out.");

    const std::string again = state.start_pairing();
    REQUIRE(state.take(ok(again, "{}"), 0));
    CHECK(state.pairing().view == PairingView::Refused);
    CHECK_FALSE(pairing_words(state.pairing()).empty());
}

TEST_CASE("a lost connection takes the code and the devices with it", "[phones]")
{
    PhonesState state = showing();
    state.take(R"({"event":"devices","items":[{"id":"a1","name":"Kitchen tablet"}]})", 0);
    state.disconnected();
    CHECK(state.pairing().view == PairingView::Lost);
    CHECK(state.pairing().url.empty());
    CHECK(state.devices().empty());
    CHECK_FALSE(state.status().has_value());

    // A result already on screen stays there.
    PhonesState done = showing();
    done.take(R"({"event":"pairing","state":"paired","device":{"name":"Field phone"}})", 0);
    done.disconnected();
    CHECK(done.pairing().view == PairingView::Paired);
}

TEST_CASE("a rename or revoke that fails says why until the next one", "[phones]")
{
    PhonesState state;
    state.take(refused(state.revoke("a1"), "It could not be saved."), 0);
    CHECK(state.problem() == "It could not be saved.");
    const std::string rename = state.rename("a1", "Kitchen");
    CHECK(state.problem().empty());
    state.take(ok(rename, "{}"), 0);
    CHECK(state.problem().empty());
}

TEST_CASE("the countdown rounds up", "[phones]")
{
    CHECK(countdown_words(120'000) == "2:00");
    CHECK(countdown_words(119'001) == "2:00");
    CHECK(countdown_words(65'000) == "1:05");
    CHECK(countdown_words(1) == "0:01");
    CHECK(countdown_words(0) == "0:00");
    CHECK(countdown_words(-5'000) == "0:00");
}

TEST_CASE("how long ago, in the unit a person would use", "[phones]")
{
    const std::int64_t now = 1'700'000'000'000;
    const auto ago = [now](std::int64_t gone) { return ago_words(now, now - gone); };
    CHECK(ago(-kHour) == "just now");
    CHECK(ago(59'000) == "just now");
    CHECK(ago(kMinute) == "1 minute ago");
    CHECK(ago(59 * kMinute) == "59 minutes ago");
    CHECK(ago(kHour) == "1 hour ago");
    CHECK(ago(23 * kHour) == "23 hours ago");
    CHECK(ago(kDay) == "1 day ago");
    CHECK(ago(13 * kDay) == "13 days ago");
    CHECK(ago(14 * kDay) == "2 weeks ago");
    CHECK(ago(60 * kDay) == "2 months ago");
    CHECK(ago(800 * kDay) == "2 years ago");
}

TEST_CASE("the line under a device", "[phones]")
{
    const std::int64_t now = 1'700'000'000'000;
    PhoneDevice device;
    device.paired_ms = now - 3 * kDay;
    CHECK(device_use_words(device, now) == "Paired 3 days ago, not used since");
    device.last_seen_ms = now - 5 * kMinute;
    device.network = "zerotier";
    CHECK(device_use_words(device, now) == "Last used 5 minutes ago over ZeroTier");
    device.connected = true;
    device.network = "lan";
    CHECK(device_use_words(device, now) == "Connected now on the local network");
}

TEST_CASE("a device's name cannot rearrange the page", "[phones]")
{
    CHECK(clean_device_name("Field phone") == "Field phone");
    CHECK(clean_device_name("  a\n\tb  ") == "a b");
    CHECK(clean_device_name("\xE2\x80\xAEgpj.exe") == "gpj.exe");
    CHECK(clean_device_name("a\xE2\x81\xA7z\xEF\xBB\xBF") == "az");
    CHECK(clean_device_name("a\xC2\x85z") == "a z");
    CHECK(clean_device_name("Stra\xC3\x9F"
                            "e") == "Stra\xC3\x9F"
                                    "e");
    CHECK(clean_device_name("\x01\x02") == "Unnamed device");
    CHECK(clean_device_name("") == "Unnamed device");

    // Cut short in the middle of a character.
    CHECK(clean_device_name("a\xE2\x80") == "a\xE2\x80");
}

TEST_CASE("the first thing in the way is the one shown", "[phones]")
{
    PhonesFacts facts;
    CHECK(phones_notice(facts) == PhonesNotice::Connecting);
    facts.link = GatewayLink::Absent;
    CHECK(phones_notice(facts) == PhonesNotice::Missing);
    facts.gateway_beside = true;
    CHECK(phones_notice(facts) == PhonesNotice::NotRunning);
    facts.starting = true;
    CHECK(phones_notice(facts) == PhonesNotice::Starting);
    facts.link = GatewayLink::Refused;
    CHECK(phones_notice(facts) == PhonesNotice::Refused);

    facts.link = GatewayLink::Connected;
    facts.starting = false;
    CHECK(phones_notice(facts) == PhonesNotice::None);

    GatewayStatus status = healthy();
    facts.status = &status;
    CHECK(phones_notice(facts) == PhonesNotice::None);

    // No ZeroTier adapter is not a missing rule, and false is.
    status.zerotier_rule = true;
    CHECK(phones_notice(facts) == PhonesNotice::None);
    status.zerotier_rule = false;
    CHECK(phones_notice(facts) == PhonesNotice::FirewallMissing);
    CHECK(firewall_words(status).find("from ZeroTier.") != std::string::npos);
    status.lan_rule = false;
    CHECK(firewall_words(status).find("the local network or ZeroTier") != std::string::npos);
    status.zerotier_rule.reset();
    CHECK(phones_notice(facts) == PhonesNotice::FirewallMissing);
    CHECK(firewall_words(status).find("from the local network.") != std::string::npos);

    // The rules there do not reach a network that was allowed.
    status.lan_rule = true;
    CHECK(phones_notice(facts) == PhonesNotice::None);
    status.networks_rule = true;
    CHECK(phones_notice(facts) == PhonesNotice::None);
    status.networks_rule = false;
    CHECK(phones_notice(facts) == PhonesNotice::FirewallMissing);
    CHECK(firewall_words(status).find("every other network") != std::string::npos);

    // Rules nobody could read are not rules that are missing.
    status.firewall_error = "no access";
    CHECK(phones_notice(facts) == PhonesNotice::FirewallUnread);
    status.listening.clear();
    CHECK(phones_notice(facts) == PhonesNotice::NoAddress);
}

TEST_CASE("the sign-in entry is quoted and has to name this program", "[phones]")
{
    const std::wstring program = L"C:\\Program Files\\Revenant\\revenant-gateway.exe";
    CHECK(run_command(program) == L"\"C:\\Program Files\\Revenant\\revenant-gateway.exe\"");
    CHECK(run_command_starts(L"\"c:\\program files\\revenant\\REVENANT-gateway.exe\"", program));
    CHECK_FALSE(run_command_starts(L"\"D:\\old\\revenant-gateway.exe\"", program));

    // Unquoted, Windows would try C:\Program.exe first.
    CHECK_FALSE(run_command_starts(program, program));
    CHECK_FALSE(run_command_starts(L"", program));
}
