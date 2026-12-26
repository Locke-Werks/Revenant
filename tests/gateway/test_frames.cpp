#include <catch2/catch_test_macros.hpp>

#include <string>

#include "tests/gateway/fixtures.h"
#include "tools/gateway/frames.h"

using namespace revenant::gateway;

namespace {

[[nodiscard]] bool decodes(const Frame& frame)
{
    switch (static_cast<FrameType>(frame.type)) {
    case FrameType::Spectrum:
        return decode_spectrum(frame.body).has_value();
    case FrameType::Sound:
        return decode_sound(frame.body).has_value();
    case FrameType::Passband:
        return decode_passband(frame.body).has_value();
    case FrameType::Image:
        return decode_image(frame.body).has_value();
    case FrameType::Json:
        break;
    }
    return true;
}

}  // namespace

TEST_CASE("Each published frame is read back, and each bad one refused", "[gateway][fixtures]")
{
    int good = 0;
    int bad = 0;
    for (const auto& [name, contents] : fixtures::all_files()) {
        if (!name.ends_with(".bin")) {
            continue;
        }
        INFO(name);
        FrameReader reader(kMaxGatewayFrame);
        reader.feed(Bytes(contents.begin(), contents.end()));
        const auto frame = reader.next();
        const bool read = frame && *frame && decodes(**frame);
        const bool should = name.find("bad-") == std::string::npos;
        CHECK(read == should);
        ++(should ? good : bad);
    }
    CHECK(good >= 8);
    CHECK(bad >= 4);
}

TEST_CASE("Frames come out whole however the stream is cut", "[gateway][frames]")
{
    Bytes stream = encode_json_frame(R"({"id":1,"op":"pong"})");
    const Bytes second = encode_frame(FrameType::Sound, Bytes{1, 2, 3});
    stream.insert(stream.end(), second.begin(), second.end());

    for (std::size_t step = 1; step <= stream.size(); ++step) {
        FrameReader reader(kMaxOpeningFrame);
        std::vector<Frame> got;
        for (std::size_t at = 0; at < stream.size(); at += step) {
            reader.feed(ByteView(stream).subspan(at, std::min(step, stream.size() - at)));
            for (;;) {
                auto frame = reader.next();
                REQUIRE(frame.has_value());
                if (!*frame) {
                    break;
                }
                got.push_back(std::move(**frame));
            }
        }
        REQUIRE(got.size() == 2);
        CHECK(std::string(got[0].body.begin(), got[0].body.end()) == R"({"id":1,"op":"pong"})");
        CHECK(got[1].type == 2);
        CHECK(got[1].body == Bytes{1, 2, 3});
        CHECK(reader.buffered() == 0);
    }
}

TEST_CASE("A frame over the limit is refused from its length alone", "[gateway][frames]")
{
    FrameReader reader(kMaxOpeningFrame);
    reader.feed(Bytes{0x01, 0x10, 0, 0});  // 4097
    CHECK_FALSE(reader.next().has_value());

    FrameReader exact(kMaxOpeningFrame);
    exact.feed(encode_frame(FrameType::Json, Bytes(kMaxOpeningFrame - 1, 'x')));
    const auto frame = exact.next();
    REQUIRE(frame.has_value());
    CHECK(frame->has_value());
}

TEST_CASE("A spectrum row has the published layout", "[gateway][frames]")
{
    SpectrumRow row;
    row.view = 1;
    row.sequence = 0x01020304;
    row.time_ns = 0x1122334455667788;
    row.px = {9, 8};
    row.trace = {7, 6};
    const Bytes body = encode_spectrum(row);
    REQUIRE(body.size() == 56);
    CHECK(body[0] == 1);
    CHECK(body[1] == kRowTrace);
    CHECK(body[4] == 4);
    CHECK(body[8] == 0x88);
    CHECK(body[48] == 2);
    CHECK(Bytes(body.begin() + 52, body.end()) == Bytes{9, 8, 7, 6});
    const auto back = decode_spectrum(body);
    REQUIRE(back.has_value());
    CHECK(back->time_ns == row.time_ns);
    CHECK(back->trace == row.trace);
}
