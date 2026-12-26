#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "tests/support/temp_path.h"
#include "tools/gateway/crypto.h"

using namespace revenant::gateway;

namespace {

struct Folder {
    std::filesystem::path path = revenant::test::unique_temp_path("revenant-gateway-crypto");
    Folder() { std::filesystem::create_directories(path); }
    ~Folder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] Bytes bytes(std::string_view text) { return {text.begin(), text.end()}; }

}  // namespace

TEST_CASE("Base64 round trips and refuses anything loose", "[gateway][crypto]")
{
    CHECK(base64(bytes("fo")) == "Zm8=");
    CHECK(base64url(Bytes{0xFB, 0xFF}) == "-_8");
    for (std::size_t n = 0; n < 40; ++n) {
        const Bytes data = random_bytes(n);
        CHECK(from_base64(base64(data)) == data);
        CHECK(from_base64url(base64url(data)) == data);
    }
    for (const std::string_view bad : {"Zm8", "Zm8==", "Zm 8", "Zm8=\n", "Z===", "-_8=", "Zm9="}) {
        INFO(bad);
        CHECK_FALSE(from_base64(bad).has_value());
    }
    CHECK_FALSE(from_base64url("+/8").has_value());
    CHECK_FALSE(from_base64url("-_8=").has_value());
}

TEST_CASE("Constant time comparison answers what an ordinary one does", "[gateway][crypto]")
{
    CHECK(constant_time_equal(bytes("abc"), bytes("abc")));
    CHECK_FALSE(constant_time_equal(bytes("abc"), bytes("abd")));
    CHECK_FALSE(constant_time_equal(bytes("abc"), bytes("ab")));
    CHECK(constant_time_equal(Bytes{}, Bytes{}));
}

TEST_CASE("A signature is good for its key and its message only", "[gateway][crypto]")
{
    const auto key = SigningKey::generate();
    const auto other = SigningKey::generate();
    const Bytes message = opening_message("auth", Bytes(32, 1), Bytes(32, 2));
    CHECK(message.size() == 18 + 1 + 4 + 1 + 64);
    Bytes signature = key.sign(message);
    CHECK(verify_signature(key.public_key(), message, signature));
    CHECK(key.sign(message) == signature);
    CHECK_FALSE(verify_signature(other.public_key(), message, signature));
    CHECK_FALSE(verify_signature(key.public_key(),
                                 opening_message("pair", Bytes(32, 1), Bytes(32, 2)), signature));
    CHECK_FALSE(verify_signature(key.public_key(), message, Bytes{}));
    signature.push_back(0);
    CHECK_FALSE(verify_signature(key.public_key(), message, signature));
}

TEST_CASE("Only a point on the curve is a public key", "[gateway][crypto]")
{
    Bytes key = SigningKey::generate().public_key();
    CHECK(key.size() == kPublicKeyBytes);
    CHECK(valid_public_key(key));
    key.back() ^= 1;
    CHECK_FALSE(valid_public_key(key));
    CHECK_FALSE(valid_public_key(Bytes(65, 4)));
    CHECK_FALSE(valid_public_key(Bytes{0}));
    CHECK_FALSE(valid_public_key(Bytes{}));
}

TEST_CASE("Protected bytes open for their own purpose only", "[gateway][crypto]")
{
    const Bytes data = bytes("something kept");
    const auto kept = protect(data, "one");
    REQUIRE(kept.has_value());
    CHECK(*kept != data);
    CHECK(unprotect(*kept, "one").value() == data);
    CHECK_FALSE(unprotect(*kept, "two").has_value());
}

TEST_CASE("The certificate is made once and kept", "[gateway][crypto]")
{
    const Folder folder;
    const auto first = load_or_make_identity(folder.path);
    REQUIRE(first.has_value());
    CHECK(first->replaced.empty());
    const auto again = load_or_make_identity(folder.path);
    REQUIRE(again.has_value());
    CHECK(again->fingerprint == first->fingerprint);
    CHECK(again->private_key_pem == first->private_key_pem);

    // On disk the key is not readable as a key.
    std::ifstream in(folder.path / "identity.bin", std::ios::binary);
    const std::string file{std::istreambuf_iterator<char>(in), {}};
    in.close();
    CHECK(file.find("PRIVATE KEY") == std::string::npos);
    CHECK_FALSE(file.empty());

    std::ofstream(folder.path / "identity.bin", std::ios::binary) << "damaged";
    const auto fresh = load_or_make_identity(folder.path);
    REQUIRE(fresh.has_value());
    CHECK(fresh->fingerprint != first->fingerprint);
    CHECK_FALSE(fresh->replaced.empty());
    CHECK(std::filesystem::exists(folder.path / "identity.bin.unreadable"));
}
