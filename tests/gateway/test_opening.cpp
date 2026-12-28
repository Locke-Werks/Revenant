#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <string>

#include "tests/gateway/fixtures.h"
#include "tests/support/temp_path.h"
#include "tools/gateway/opening.h"

using namespace revenant::gateway;
using namespace std::chrono_literals;

namespace {

struct Folder {
    std::filesystem::path path = revenant::test::unique_temp_path("revenant-gateway-opening");
    Folder() { std::filesystem::create_directories(path); }
    ~Folder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] std::string replaced(std::string text, std::string_view from, std::string_view to)
{
    for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

[[nodiscard]] bool contains(std::string_view text, std::string_view part)
{
    return text.find(part) != std::string_view::npos;
}

}  // namespace

TEST_CASE("Each opening example ends as published", "[gateway][opening][fixtures]")
{
    const fixtures::OpeningSetup setup = fixtures::opening_setup();
    for (const fixtures::OpeningCase& c : fixtures::opening_cases()) {
        INFO(c.name);
        const Folder folder;
        auto devices = DeviceStore::open(folder.path);
        REQUIRE(devices.has_value());
        std::string id = "none";
        if (c.paired) {
            const auto device = (*devices)->pair(setup.client_key, "Old name", 1);
            REQUIRE(device.has_value());
            id = device->id;
        }

        // The gateway makes its own codes, so the example's is swapped for it.
        PairingCode code;
        const SteadyTime start{};
        SteadyTime now = start;
        Bytes shown = setup.code;
        if (c.code_state != "none") {
            shown = code.start(now);
        }
        if (c.code_state == "spent") {
            REQUIRE(code.spend(shown, "192.0.2.9", now) == PairingCode::Try::Right);
        } else if (c.code_state == "cancelled") {
            code.cancel();
        } else if (c.code_state == "tooOld") {
            now += 10min;
        }

        Opening opening(setup.fingerprint, code, **devices, "192.0.2.7", "lan");
        opening.set_nonce(c.nonce);
        const std::string text = replaced(replaced(c.message, setup.device, id),
                                          base64url(setup.code), base64url(shown));
        const Opening::Result result = opening.answer(text, now, 1000);
        CHECK(result.opened.has_value() == c.opens);
        if (c.opens) {
            CHECK(result.refusal.empty());
            CHECK(result.opened->version == 1);
            CHECK(result.opened->device.key == setup.client_key);
            CHECK((*devices)->list().size() == 1);
            if (c.paired) {
                CHECK(result.opened->device.id == id);
            }
            if (result.opened->paired) {
                CHECK((*devices)->list().front().name == "Kitchen phone");
            }
        } else if (c.error.empty()) {
            CHECK(result.refusal.empty());
        } else {
            CHECK(contains(result.refusal, "\"code\":\"" + c.error + "\""));
            CHECK((*devices)->list().size() == (c.paired ? 1U : 0U));
        }
    }
}

TEST_CASE("A bad signature does not spend the code", "[gateway][opening]")
{
    const Folder folder;
    auto devices = DeviceStore::open(folder.path);
    REQUIRE(devices.has_value());
    PairingCode code;
    const SteadyTime now{};
    const Bytes shown = code.start(now);
    const auto key = SigningKey::generate();
    const Digest print = sha256(shown);

    Opening opening(print, code, **devices, "192.0.2.7", "lan");
    const std::string text = R"({"id":1,"op":"pair","args":{"v":1,"name":"x","code":")" +
                             base64url(shown) + R"(","key":")" + base64(key.public_key()) +
                             R"(","sig":")" + base64(key.sign(shown)) + "\"}}";
    CHECK(contains(opening.answer(text, now, 0).refusal, "bad_sig"));
    CHECK(code.state(now) == PairingCode::State::Showing);
}

TEST_CASE("Five wrong codes from one address cancel the code", "[gateway][opening]")
{
    PairingCode code;
    const SteadyTime now{};
    const Bytes shown = code.start(now);
    const Bytes wrong(16, 1);
    for (int i = 0; i < 4; ++i) {
        CHECK(code.spend(wrong, "192.0.2.7", now) == PairingCode::Try::Wrong);
        CHECK(code.spend(wrong, "192.0.2.8", now) == PairingCode::Try::Wrong);
    }
    CHECK(code.state(now) == PairingCode::State::Showing);
    CHECK(code.spend(wrong, "192.0.2.7", now) == PairingCode::Try::Wrong);
    CHECK(code.state(now) == PairingCode::State::TooManyTries);
    CHECK(code.spend(shown, "192.0.2.9", now) == PairingCode::Try::Expired);
}

TEST_CASE("A code lasts ten minutes and a new one replaces it", "[gateway][opening]")
{
    PairingCode code;
    const SteadyTime now{};
    const Bytes first = code.start(now);
    CHECK(first.size() == 16);
    CHECK(code.remaining(now) == 10min);
    CHECK_FALSE(code.remaining(now + 10min).has_value());
    CHECK(code.state(now + 10min) == PairingCode::State::Expired);
    const Bytes second = code.start(now);
    CHECK(first != second);
    CHECK(code.spend(first, "a", now) == PairingCode::Try::Expired);
    CHECK(code.spend(second, "a", now) == PairingCode::Try::Right);
    CHECK(code.spend(second, "a", now) == PairingCode::Try::Expired);
}

TEST_CASE("The limits on connections that have not authenticated", "[gateway][opening]")
{
    const SteadyTime now{};
    SECTION("four at once for an address, six for strangers, eight in all")
    {
        OpeningLimits limits;
        std::uint64_t id = 0;
        for (int i = 0; i < 4; ++i) {
            CHECK(limits.admit(++id, "a", now));
        }
        CHECK_FALSE(limits.admit(++id, "a", now));
        REQUIRE(limits.admit(100, "known", now) == true);
        limits.opened(100);
        for (int i = 0; i < 2; ++i) {
            CHECK(limits.admit(++id, "b", now));
        }
        CHECK_FALSE(limits.admit(++id, "b", now));
        CHECK_FALSE(limits.admit(++id, "c", now));
        CHECK(limits.admit(101, "known", now));
        CHECK(limits.admit(102, "known", now));
        CHECK_FALSE(limits.admit(103, "known", now));
        limits.closed(101);
        limits.closed(102);
        limits.closed(1);
        CHECK(limits.admit(++id, "c", now));
    }
    SECTION("sixty a minute for an address")
    {
        OpeningLimits limits;
        for (std::uint64_t i = 1; i <= 60; ++i) {
            REQUIRE(limits.admit(i, "a", now));
            limits.opened(i);
        }
        CHECK_FALSE(limits.admit(61, "a", now + 59s));
        CHECK(limits.admit(62, "a", now + 61s));
    }
    SECTION("a hundred and twenty a minute from strangers, and none of it holds up a known one")
    {
        OpeningLimits limits;
        REQUIRE(limits.admit(1000, "known", now));
        limits.opened(1000);
        std::uint64_t admitted = 0;
        for (std::uint64_t i = 1; i <= 200; ++i) {
            if (limits.admit(i, "s" + std::to_string(i), now)) {
                limits.closed(i);
                ++admitted;
            }
        }
        CHECK(admitted <= 120);
        CHECK(admitted >= 119);
        CHECK(limits.admit(1001, "known", now));
    }
}

TEST_CASE("Refused peers cannot fill the log", "[gateway][opening]")
{
    const SteadyTime now{};
    RefusedPeers refused;
    CHECK(refused.should_say(1, now));
    CHECK_FALSE(refused.should_say(1, now + 59min));
    CHECK(refused.should_say(1, now + 60min));

    int said = 0;
    for (Ipv4 peer = 100; peer < 1100; ++peer) {
        said += refused.should_say(peer, now + 61min) ? 1 : 0;
    }
    CHECK(said == 19);
    CHECK(refused.should_say(2000, now + 121min));
}

TEST_CASE("The hello says a version and a nonce and nothing else", "[gateway][opening]")
{
    const Folder folder;
    auto devices = DeviceStore::open(folder.path);
    REQUIRE(devices.has_value());
    PairingCode code;
    const Opening a(Digest{}, code, **devices, "a", "lan");
    const Opening b(Digest{}, code, **devices, "a", "lan");
    CHECK(a.nonce().size() == 32);
    CHECK(a.nonce() != b.nonce());
    CHECK(a.hello() ==
          R"({"event":"hello","v":1,"min":1,"nonce":")" + base64(a.nonce()) + "\"}");
}
