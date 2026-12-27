#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tools/gateway/base/protocol.h"
#include "tools/gateway/wire.h"

namespace base = revenant::gateway::base;

namespace {

// A message read the way the gateway reads one.
std::optional<base::Command> parse(std::string_view text) {
    auto parsed = revenant::gateway::parse_client_message(text);
    if (!parsed || parsed->refusal) return std::nullopt;
    return std::move(parsed->command);
}

bool contains(const std::string& hay, std::string_view needle) {
    return hay.find(needle) != std::string::npos;
}

}  // namespace

TEST_CASE("a well-formed command reads back", "[gateway][protocol]") {
    auto c = parse(R"({"id":7,"op":"tune","args":{"vrx":3,"hz":146520000.5,)"
                               R"("mode":"nfm","on":true,"gain":-12}})");
    REQUIRE(c.has_value());
    CHECK(c->id == 7);
    CHECK(c->op == "tune");
    CHECK(c->has("vrx"));
    CHECK_FALSE(c->has("nope"));
    CHECK(c->get_u64("vrx").value() == 3);
    CHECK(c->get_double("hz").value() == 146520000.5);
    CHECK(c->get_string("mode").value() == "nfm");
    CHECK(c->get_bool("on").value() == true);
    CHECK(c->get_i64("gain").value() == -12);
}

TEST_CASE("Command args survive a move and a copy", "[gateway][protocol]") {
    auto c = parse(R"({"id":1,"op":"setGain","args":{"db":4}})");
    REQUIRE(c.has_value());
    base::Command moved = std::move(*c);
    base::Command copy = moved;
    std::vector<base::Command> v;
    for (int i = 0; i < 50; ++i) v.push_back(copy);  // forces reallocation
    CHECK(moved.get_u64("db").value() == 4);
    CHECK(v.back().get_u64("db").value() == 4);
}

TEST_CASE("Missing args means an empty object", "[gateway][protocol]") {
    auto c = parse(R"({"id":2,"op":"listSources"})");
    REQUIRE(c.has_value());
    CHECK_FALSE(c->has("x"));
    auto r = c->get_u64("x");
    REQUIRE_FALSE(r.has_value());
    CHECK(contains(r.error().message, "x"));
}

TEST_CASE("Argument getters name the key on a type or range error", "[gateway][protocol]") {
    auto c = parse(R"({"id":1,"op":"tune","args":{"s":"a","n":-1,"f":1.5,)"
                               R"("big":1e30,"b":1}})");
    REQUIRE(c.has_value());
    for (auto* key : {"s", "n", "f", "big"}) {
        auto r = c->get_u64(key);
        REQUIRE_FALSE(r.has_value());
        CHECK(contains(r.error().message, key));
    }
    CHECK_FALSE(c->get_string("n").has_value());
    CHECK_FALSE(c->get_bool("b").has_value());
    CHECK_FALSE(c->get_double("s").has_value());
    CHECK_FALSE(c->get_i64("f").has_value());
    CHECK(c->get_double("f").value() == 1.5);
    CHECK(c->get_i64("n").value() == -1);
}

TEST_CASE("Replies have the exact shape", "[gateway][protocol]") {
    CHECK(base::ok_reply(5) == R"({"id":5,"ok":true,"result":null})");
    CHECK(base::ok_reply(5, R"({"a":1})") == R"({"id":5,"ok":true,"result":{"a":1}})");
    CHECK(base::ok_reply(18446744073709551615ull).find("18446744073709551615") !=
          std::string::npos);
}

TEST_CASE("Text goes through verbatim apart from escaping", "[gateway][protocol]") {
    CHECK(base::json_string("say \"hi\"\\ \n\t") == R"("say \"hi\"\\ \n\t")");
    CHECK(base::json_string("caf\xC3\xA9 \xE2\x82\xAC") == "\"caf\xC3\xA9 \xE2\x82\xAC\"");
    // Invalid UTF-8 becomes U+FFFD so the message stays valid.
    CHECK(base::json_string("a\xFF" "b") == "\"a\xEF\xBF\xBD" "b\"");
    CHECK(base::json_string(std::string("a\0b", 3)) == R"("a\u0000b")");
    // A truncated multibyte sequence: one U+FFFD per orphaned byte.
    CHECK(base::json_string("x\xE2\x82") == "\"x\xEF\xBF\xBD\xEF\xBF\xBD\"");
}

TEST_CASE("Events carry their name first", "[gateway][protocol]") {
    CHECK(base::event("vrxRemoved") == R"({"event":"vrxRemoved"})");

    base::JsonObject o;
    o.add_u64("vrx", 3).add_string("mode", "nfm").add_bool("open", false).add_double("hz", 1.5);
    o.add_i64("db", -7).add_null("x").add_raw("list", "[1,2]");
    CHECK(base::event("vrxStatus", o) ==
          R"({"event":"vrxStatus","vrx":3,"mode":"nfm","open":false,"hz":1.5,)"
          R"("db":-7,"x":null,"list":[1,2]})");

    base::JsonObject bad;
    bad.add_string("event", "hijack").add_u64("n", 1);
    CHECK(base::event("link", bad) == R"({"event":"link","n":1})");
}

TEST_CASE("Non-finite doubles are written as null", "[gateway][protocol]") {
    base::JsonObject o;
    o.add_double("a", std::numeric_limits<double>::quiet_NaN());
    o.add_double("b", std::numeric_limits<double>::infinity());
    CHECK(o.str() == R"({"a":null,"b":null})");
}

TEST_CASE("A built reply parses back through the codec", "[gateway][protocol]") {
    base::JsonObject o;
    o.add_string("note", "q\"\\\n\xE2\x82\xAC").add_u64("n", 42);
    const std::string text = base::event("source", o);

    capnp::JsonCodec codec;
    capnp::MallocMessageBuilder mb;
    auto root = mb.initRoot<capnp::JsonValue>();
    codec.decodeRaw(kj::arrayPtr(text.data(), text.size()), root);
    REQUIRE(root.which() == capnp::JsonValue::OBJECT);
    CHECK(root.getObject().size() == 3);
}
