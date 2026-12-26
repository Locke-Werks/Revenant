#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>

#include "tests/support/temp_path.h"
#include "tools/gateway/admin_wire.h"
#include "tools/gateway/devices.h"

using namespace revenant::gateway;

namespace {

struct Folder {
    std::filesystem::path path = revenant::test::unique_temp_path("revenant-gateway-devices");
    Folder() { std::filesystem::create_directories(path); }
    ~Folder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] std::unique_ptr<DeviceStore> open(const Folder& folder, std::string* lost = nullptr)
{
    auto store = DeviceStore::open(folder.path, lost);
    REQUIRE(store.has_value());
    return std::move(*store);
}

}  // namespace

TEST_CASE("Paired devices are there after a restart, in order", "[gateway][devices]")
{
    const Folder folder;
    const Bytes key_a = SigningKey::generate().public_key();
    const Bytes key_b = SigningKey::generate().public_key();
    std::string a;
    {
        auto store = open(folder);
        int changes = 0;
        store->on_change([&] { ++changes; });
        a = store->pair(key_a, "Kitchen phone", 100)->id;
        REQUIRE(store->pair(key_b, "Tablet", 200).has_value());
        REQUIRE(store->set_setting(a, "waterfallTheme", R"("ember")").has_value());
        CHECK(changes == 2);  // a setting changes nothing the list shows
        store->seen(a, 300, "zerotier", "198.51.100.7");
        store->flush();
    }
    auto store = open(folder);
    const auto list = store->list();
    REQUIRE(list.size() == 2);
    CHECK(list[0].id == a);
    CHECK(list[0].key == key_a);
    CHECK(list[0].name == "Kitchen phone");
    CHECK(list[0].paired_ms == 100);
    CHECK(list[0].last_seen_ms == 300);
    CHECK(list[0].network == "zerotier");
    CHECK(list[0].settings.at("waterfallTheme") == R"("ember")");
    CHECK_FALSE(list[1].last_seen_ms.has_value());

    // Pairing the same key again keeps its place.
    const auto again = store->pair(key_a, "New name", 400);
    REQUIRE(again.has_value());
    CHECK(again->id == a);
    CHECK(store->list().front().name == "New name");
    CHECK(store->list().size() == 2);
}

TEST_CASE("Rename and remove refuse a device that is not there", "[gateway][devices]")
{
    const Folder folder;
    auto store = open(folder);
    const auto id = store->pair(SigningKey::generate().public_key(), "Phone", 1)->id;
    CHECK(store->rename(id, "  Hall phone\n") == "Hall phone");
    CHECK_FALSE(store->rename("nobody", "x").has_value());
    CHECK(store->remove(id).has_value());
    CHECK_FALSE(store->remove(id).has_value());
    CHECK_FALSE(store->find(id).has_value());
    CHECK(open(folder)->list().empty());
}

TEST_CASE("A damaged list is moved aside and said", "[gateway][devices]")
{
    const Folder folder;
    std::ofstream(folder.path / "devices.bin") << "not a list";
    std::string lost;
    CHECK(open(folder, &lost)->list().empty());
    CHECK_FALSE(lost.empty());
    CHECK(std::filesystem::exists(folder.path / "devices.bin.unreadable"));
}

TEST_CASE("Names are made fit to show", "[gateway][devices]")
{
    CHECK(clean_device_name("") == "Unnamed device");
    CHECK(clean_device_name(" \t\x01 ") == "Unnamed device");
    CHECK(clean_device_name("a\x07"
                            "b") == "a b");
    const std::string long_name = clean_device_name(std::string(63, 'x') + "\xC3\xA9");
    CHECK(long_name == std::string(63, 'x'));
    CHECK(clean_device_name(std::string(500, 'y')).size() == kMaxDeviceName);
}
