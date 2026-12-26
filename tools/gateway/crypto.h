// The cryptography pairing needs, over the OpenSSL that already carries TLS,
// and DPAPI for what is kept on disk.
//
// Nothing here logs, and no error text carries key material, a code or a
// signature.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"

namespace revenant::gateway {

using Bytes = std::vector<std::uint8_t>;
using ByteView = std::span<const std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;

// The 65 byte uncompressed point, 04 then X then Y.
inline constexpr std::size_t kPublicKeyBytes = 65;

[[nodiscard]] Digest sha256(ByteView data);

// Compares every byte whatever the first difference is. Unequal lengths are
// unequal, and the length is not a secret here.
[[nodiscard]] bool constant_time_equal(ByteView a, ByteView b);

// From the system's generator. Ends the process when it fails: there is no
// safe answer to a missing source of randomness.
[[nodiscard]] Bytes random_bytes(std::size_t count);

[[nodiscard]] std::string base64(ByteView data);
[[nodiscard]] std::string base64url(ByteView data);  // no padding
// Strict: the exact alphabet, right padding, no spaces. Nothing on any fault.
[[nodiscard]] std::optional<Bytes> from_base64(std::string_view text);
[[nodiscard]] std::optional<Bytes> from_base64url(std::string_view text);

// Whether these are the bytes of a point on P-256.
[[nodiscard]] bool valid_public_key(ByteView key);

// ECDSA P-256 with SHA-256 over message, signature DER encoded.
[[nodiscard]] bool verify_signature(ByteView public_key, ByteView message, ByteView signature);

// The bytes a client signs to open a connection:
// "revenant-remote-v1" 00 purpose 00 nonce fingerprint.
[[nodiscard]] Bytes opening_message(std::string_view purpose, ByteView nonce, ByteView fingerprint);

// A client's key. The gateway never has one; the test client and the fixtures
// do.
class SigningKey {
public:
    [[nodiscard]] static SigningKey generate();
    // The 32 byte private scalar, for a key written in a fixture.
    [[nodiscard]] static std::optional<SigningKey> from_scalar(ByteView scalar);
    SigningKey(SigningKey&&) noexcept;
    SigningKey& operator=(SigningKey&&) noexcept;
    ~SigningKey();

    [[nodiscard]] Bytes public_key() const;
    [[nodiscard]] Bytes sign(ByteView message) const;

private:
    struct Impl;
    explicit SigningKey(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- Files only this user can read -----------------------------------------

// DPAPI for the signed-in user. `purpose` is bound in, so one file's contents
// cannot be put in another's place.
[[nodiscard]] Expected<Bytes> protect(ByteView data, std::string_view purpose);
[[nodiscard]] Expected<Bytes> unprotect(ByteView data, std::string_view purpose);

// Protected contents, written to a new file that is renamed over the old, so a
// crash leaves one whole version. The file's DACL is this account and SYSTEM.
[[nodiscard]] Status write_protected(const std::filesystem::path& path, ByteView data,
                                     std::string_view purpose);
// Nothing when there is no file; an error when there is one that cannot be read.
[[nodiscard]] Expected<std::optional<Bytes>> read_protected(const std::filesystem::path& path,
                                                            std::string_view purpose);

// ---- The certificate --------------------------------------------------------

// The gateway's one certificate: self-signed, P-256, made once and kept.
// Clients trust its fingerprint and nothing else about it.
struct Identity {
    std::string certificate_pem;
    std::string private_key_pem;
    Digest fingerprint{};  // SHA-256 of the DER certificate
    // Why an earlier identity could not be used, when there was one. Every
    // paired client then refuses this gateway and has to pair again, so it is
    // said out loud.
    std::string replaced;
};

[[nodiscard]] Expected<Identity> make_identity();

// identity.bin under dir. A file that cannot be read is moved aside, not
// deleted, and a new identity is made.
[[nodiscard]] Expected<Identity> load_or_make_identity(const std::filesystem::path& dir);

}  // namespace revenant::gateway
