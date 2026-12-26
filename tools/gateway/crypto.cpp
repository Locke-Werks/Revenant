#include "tools/gateway/crypto.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <system_error>
#include <utility>

#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/obj_mac.h>
#include <openssl/param_build.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

// After OpenSSL: wincrypt.h defines X509_NAME and friends as macros.
#include <windows.h>
#include <dpapi.h>

#include "core/rpc/token.h"

namespace revenant::gateway {

namespace {

template <auto Free>
struct Deleter {
    template <class T>
    void operator()(T* p) const
    {
        Free(p);
    }
};
using Pkey = std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY_free>>;
using PkeyCtx = std::unique_ptr<EVP_PKEY_CTX, Deleter<EVP_PKEY_CTX_free>>;
using MdCtx = std::unique_ptr<EVP_MD_CTX, Deleter<EVP_MD_CTX_free>>;
using Certificate = std::unique_ptr<X509, Deleter<X509_free>>;
using Bio = std::unique_ptr<BIO, Deleter<BIO_free_all>>;
using Bignum = std::unique_ptr<BIGNUM, Deleter<BN_clear_free>>;
using Group = std::unique_ptr<EC_GROUP, Deleter<EC_GROUP_free>>;
using Point = std::unique_ptr<EC_POINT, Deleter<EC_POINT_free>>;
using ParamBuild = std::unique_ptr<OSSL_PARAM_BLD, Deleter<OSSL_PARAM_BLD_free>>;
using Params = std::unique_ptr<OSSL_PARAM, Deleter<OSSL_PARAM_free>>;

constexpr char kGroupName[] = "prime256v1";

// Leaves no error behind for the TLS code, which reads the same queue.
void clear_errors() { ERR_clear_error(); }

[[nodiscard]] Pkey public_pkey(ByteView key)
{
    if (key.size() != kPublicKeyBytes || key[0] != 0x04) {
        return nullptr;
    }
    const PkeyCtx ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME,
                                         const_cast<char*>(kGroupName), 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY,
                                          const_cast<std::uint8_t*>(key.data()), key.size()),
        OSSL_PARAM_construct_end(),
    };
    EVP_PKEY* raw = nullptr;
    // Fails for a point that is not on the curve.
    const bool ok = ctx && EVP_PKEY_fromdata_init(ctx.get()) == 1 &&
                    EVP_PKEY_fromdata(ctx.get(), &raw, EVP_PKEY_PUBLIC_KEY, params) == 1;
    Pkey out(raw);
    clear_errors();
    return ok ? std::move(out) : nullptr;
}

[[nodiscard]] std::string pem_of(const Bio& bio)
{
    char* data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return size > 0 ? std::string(data, static_cast<std::size_t>(size)) : std::string();
}

[[nodiscard]] std::optional<Bytes> decode64(std::string_view text, char c62, char c63,
                                            bool padded)
{
    const auto value = [&](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == c62) return 62;
        if (c == c63) return 63;
        return -1;
    };
    std::size_t length = text.size();
    if (padded) {
        if (length % 4 != 0) {
            return std::nullopt;
        }
        for (int i = 0; i < 2 && length > 0 && text[length - 1] == '='; ++i) {
            --length;
        }
    }
    if (length % 4 == 1) {
        return std::nullopt;
    }
    Bytes out;
    out.reserve(length * 3 / 4);
    std::uint32_t bits = 0;
    int held = 0;
    for (std::size_t i = 0; i < length; ++i) {
        const int v = value(text[i]);
        if (v < 0) {
            return std::nullopt;
        }
        bits = (bits << 6) | static_cast<std::uint32_t>(v);
        held += 6;
        if (held >= 8) {
            held -= 8;
            out.push_back(static_cast<std::uint8_t>(bits >> held));
        }
    }
    // One value, one spelling: leftover bits must be zero.
    if ((bits & ((1U << held) - 1U)) != 0) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::string encode64(ByteView data, const char* alphabet, bool pad)
{
    std::string out;
    out.reserve((data.size() + 2) / 3 * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        const std::size_t have = std::min<std::size_t>(3, data.size() - i);
        const std::uint32_t v = (std::uint32_t{data[i]} << 16) |
                                (have > 1 ? std::uint32_t{data[i + 1]} << 8 : 0U) |
                                (have > 2 ? std::uint32_t{data[i + 2]} : 0U);
        for (std::size_t j = 0; j < 4; ++j) {
            if (j <= have) {
                out.push_back(alphabet[(v >> (18 - 6 * j)) & 63U]);
            } else if (pad) {
                out.push_back('=');
            }
        }
    }
    return out;
}

[[nodiscard]] Error windows_error(std::string what)
{
    const DWORD code = GetLastError();
    return Error(std::move(what) + " failed with Windows error " + std::to_string(code), code);
}

[[nodiscard]] DATA_BLOB blob_of(ByteView data)
{
    return DATA_BLOB{static_cast<DWORD>(data.size()), const_cast<BYTE*>(data.data())};
}

[[nodiscard]] Bytes take_blob(DATA_BLOB& blob)
{
    Bytes out(blob.pbData, blob.pbData + blob.cbData);
    SecureZeroMemory(blob.pbData, blob.cbData);
    LocalFree(blob.pbData);
    return out;
}

[[nodiscard]] ByteView view_of(std::string_view text)
{
    return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

[[nodiscard]] Expected<Identity> identity_of(X509* certificate, EVP_PKEY* key)
{
    Identity out;
    const Bio cert_bio(BIO_new(BIO_s_mem()));
    const Bio key_bio(BIO_new(BIO_s_mem()));
    if (!cert_bio || !key_bio || PEM_write_bio_X509(cert_bio.get(), certificate) != 1 ||
        PEM_write_bio_PrivateKey(key_bio.get(), key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        clear_errors();
        return fail("could not write the gateway's certificate");
    }
    out.certificate_pem = pem_of(cert_bio);
    out.private_key_pem = pem_of(key_bio);

    unsigned char* der = nullptr;
    const int size = i2d_X509(certificate, &der);
    if (size <= 0) {
        clear_errors();
        return fail("could not encode the gateway's certificate");
    }
    out.fingerprint = sha256({der, static_cast<std::size_t>(size)});
    OPENSSL_free(der);
    return out;
}

constexpr std::string_view kIdentityPurpose = "identity";

// identity.bin holds the certificate's PEM followed by the key's.
[[nodiscard]] Expected<Identity> parse_identity(const Bytes& contents)
{
    const auto bio = [&] {
        return Bio(BIO_new_mem_buf(contents.data(), static_cast<int>(contents.size())));
    };
    const Certificate certificate(PEM_read_bio_X509(bio().get(), nullptr, nullptr, nullptr));
    const Pkey key(PEM_read_bio_PrivateKey(bio().get(), nullptr, nullptr, nullptr));
    const bool match =
        certificate && key && X509_check_private_key(certificate.get(), key.get()) == 1;
    clear_errors();
    if (!match) {
        return fail("the file holds no certificate with its key");
    }
    return identity_of(certificate.get(), key.get());
}

}  // namespace

Digest sha256(ByteView data)
{
    Digest out{};
    SHA256(data.data(), data.size(), out.data());
    return out;
}

bool constant_time_equal(ByteView a, ByteView b)
{
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

Bytes random_bytes(std::size_t count)
{
    Bytes out(count);
    if (count != 0 && RAND_bytes(out.data(), static_cast<int>(count)) != 1) {
        std::fputs("revenant-gateway: the system's random generator failed\n", stderr);
        std::abort();
    }
    return out;
}

std::string base64(ByteView data)
{
    return encode64(data, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", true);
}

std::string base64url(ByteView data)
{
    return encode64(data, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_", false);
}

std::optional<Bytes> from_base64(std::string_view text) { return decode64(text, '+', '/', true); }

std::optional<Bytes> from_base64url(std::string_view text)
{
    return decode64(text, '-', '_', false);
}

bool valid_public_key(ByteView key)
{
    const Pkey pkey = public_pkey(key);
    if (!pkey) {
        return false;
    }
    const PkeyCtx ctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr));
    const bool ok = ctx && EVP_PKEY_public_check(ctx.get()) == 1;
    clear_errors();
    return ok;
}

bool verify_signature(ByteView public_key, ByteView message, ByteView signature)
{
    const Pkey pkey = public_pkey(public_key);
    if (!pkey || signature.empty()) {
        return false;
    }
    const MdCtx ctx(EVP_MD_CTX_new());
    const bool ok = ctx &&
                    EVP_DigestVerifyInit(ctx.get(), nullptr, EVP_sha256(), nullptr, pkey.get()) == 1 &&
                    EVP_DigestVerify(ctx.get(), signature.data(), signature.size(), message.data(),
                                     message.size()) == 1;
    clear_errors();
    return ok;
}

Bytes opening_message(std::string_view purpose, ByteView nonce, ByteView fingerprint)
{
    constexpr std::string_view kContext = "revenant-remote-v1";
    Bytes out(kContext.begin(), kContext.end());
    out.push_back(0);
    out.insert(out.end(), purpose.begin(), purpose.end());
    out.push_back(0);
    out.insert(out.end(), nonce.begin(), nonce.end());
    out.insert(out.end(), fingerprint.begin(), fingerprint.end());
    return out;
}

// ---- SigningKey ----------------------------------------------------------------

struct SigningKey::Impl {
    Pkey key;
};

SigningKey::SigningKey(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SigningKey::SigningKey(SigningKey&&) noexcept = default;
SigningKey& SigningKey::operator=(SigningKey&&) noexcept = default;
SigningKey::~SigningKey() = default;

SigningKey SigningKey::generate()
{
    for (;;) {
        // Zero and the group order are the only refusals, each one in 2^256.
        if (auto key = from_scalar(random_bytes(32))) {
            return std::move(*key);
        }
    }
}

std::optional<SigningKey> SigningKey::from_scalar(ByteView scalar)
{
    if (scalar.size() != 32) {
        return std::nullopt;
    }
    const Group group(EC_GROUP_new_by_curve_name(NID_X9_62_prime256v1));
    const Bignum d(BN_secure_new());
    if (!group || !d || BN_bin2bn(scalar.data(), 32, d.get()) == nullptr || BN_is_zero(d.get()) ||
        BN_cmp(d.get(), EC_GROUP_get0_order(group.get())) >= 0) {
        clear_errors();
        return std::nullopt;
    }
    const Point point(EC_POINT_new(group.get()));
    std::array<std::uint8_t, kPublicKeyBytes> encoded{};
    if (!point || EC_POINT_mul(group.get(), point.get(), d.get(), nullptr, nullptr, nullptr) != 1 ||
        EC_POINT_point2oct(group.get(), point.get(), POINT_CONVERSION_UNCOMPRESSED, encoded.data(),
                           encoded.size(), nullptr) != encoded.size()) {
        clear_errors();
        return std::nullopt;
    }
    const ParamBuild build(OSSL_PARAM_BLD_new());
    if (!build ||
        OSSL_PARAM_BLD_push_utf8_string(build.get(), OSSL_PKEY_PARAM_GROUP_NAME, kGroupName, 0) != 1 ||
        OSSL_PARAM_BLD_push_BN(build.get(), OSSL_PKEY_PARAM_PRIV_KEY, d.get()) != 1 ||
        OSSL_PARAM_BLD_push_octet_string(build.get(), OSSL_PKEY_PARAM_PUB_KEY, encoded.data(),
                                         encoded.size()) != 1) {
        clear_errors();
        return std::nullopt;
    }
    const Params params(OSSL_PARAM_BLD_to_param(build.get()));
    const PkeyCtx ctx(EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr));
    EVP_PKEY* raw = nullptr;
    if (!params || !ctx || EVP_PKEY_fromdata_init(ctx.get()) != 1 ||
        EVP_PKEY_fromdata(ctx.get(), &raw, EVP_PKEY_KEYPAIR, params.get()) != 1) {
        clear_errors();
        return std::nullopt;
    }
    auto impl = std::make_unique<Impl>();
    impl->key.reset(raw);
    return SigningKey(std::move(impl));
}

Bytes SigningKey::public_key() const
{
    Bytes out(kPublicKeyBytes);
    std::size_t size = 0;
    if (EVP_PKEY_get_octet_string_param(impl_->key.get(), OSSL_PKEY_PARAM_PUB_KEY, out.data(),
                                        out.size(), &size) != 1) {
        size = 0;
    }
    clear_errors();
    out.resize(size);
    return out;
}

Bytes SigningKey::sign(ByteView message) const
{
    const MdCtx ctx(EVP_MD_CTX_new());
    std::size_t size = 0;
    EVP_PKEY_CTX* options = nullptr;
    // RFC 6979: the same message gives the same signature, so the fixtures come
    // out the same each time they are made.
    unsigned int deterministic = 1;
    const OSSL_PARAM params[] = {
        OSSL_PARAM_construct_uint(OSSL_SIGNATURE_PARAM_NONCE_TYPE, &deterministic),
        OSSL_PARAM_construct_end(),
    };
    if (!ctx ||
        EVP_DigestSignInit(ctx.get(), &options, EVP_sha256(), nullptr, impl_->key.get()) != 1 ||
        EVP_PKEY_CTX_set_params(options, params) != 1 ||
        EVP_DigestSign(ctx.get(), nullptr, &size, message.data(), message.size()) != 1) {
        clear_errors();
        return {};
    }
    Bytes out(size);
    if (EVP_DigestSign(ctx.get(), out.data(), &size, message.data(), message.size()) != 1) {
        size = 0;
    }
    clear_errors();
    out.resize(size);
    return out;
}

// ---- Files -----------------------------------------------------------------------

Expected<Bytes> protect(ByteView data, std::string_view purpose)
{
    DATA_BLOB in = blob_of(data);
    DATA_BLOB entropy = blob_of(view_of(purpose));
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"Revenant gateway", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
        return std::unexpected(windows_error("protecting the file for this account"));
    }
    return take_blob(out);
}

Expected<Bytes> unprotect(ByteView data, std::string_view purpose)
{
    DATA_BLOB in = blob_of(data);
    DATA_BLOB entropy = blob_of(view_of(purpose));
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                            &out)) {
        return std::unexpected(windows_error("reading the file as this account"));
    }
    return take_blob(out);
}

Status write_protected(const std::filesystem::path& path, ByteView data, std::string_view purpose)
{
    const auto sealed = protect(data, purpose);
    if (!sealed) {
        return std::unexpected(sealed.error());
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);

    // A name of its own, since write_private_file sets its DACL only on a file
    // it creates.
    std::filesystem::path fresh = path;
    fresh += L".new-" + std::to_wstring(GetCurrentProcessId());
    std::filesystem::remove(fresh, ec);
    const std::u8string name = fresh.u8string();
    const std::string_view contents(reinterpret_cast<const char*>(sealed->data()), sealed->size());
    if (auto written = rpc::write_private_file(
            std::string(reinterpret_cast<const char*>(name.data()), name.size()), contents, false);
        !written) {
        return written;
    }
    if (!MoveFileExW(fresh.c_str(), path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Error error = windows_error("putting the new file in place");
        std::filesystem::remove(fresh, ec);
        return std::unexpected(std::move(error));
    }
    return {};
}

Expected<std::optional<Bytes>> read_protected(const std::filesystem::path& path,
                                              std::string_view purpose)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) && !ec) {
        return std::optional<Bytes>();
    }
    std::ifstream in(path, std::ios::binary);
    Bytes sealed((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in || sealed.empty()) {
        return fail("the file is empty or cannot be read");
    }
    auto plain = unprotect(sealed, purpose);
    if (!plain) {
        return std::unexpected(plain.error());
    }
    return std::optional<Bytes>(std::move(*plain));
}

// ---- The certificate -------------------------------------------------------------

Expected<Identity> make_identity()
{
    const auto failed = [] {
        clear_errors();
        return fail("could not make the gateway's certificate");
    };
    const Pkey key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", kGroupName));
    const Certificate certificate(X509_new());
    if (!key || !certificate || X509_set_version(certificate.get(), X509_VERSION_3) != 1) {
        return failed();
    }
    Bytes serial = random_bytes(16);
    serial[0] = static_cast<std::uint8_t>((serial[0] & 0x7F) | 0x40);
    const Bignum number(BN_bin2bn(serial.data(), static_cast<int>(serial.size()), nullptr));
    constexpr unsigned char kName[] = "Revenant gateway";
    X509_NAME* name = X509_get_subject_name(certificate.get());
    // Dates only because the format has them: a client looks at the fingerprint
    // and nothing else, so an expiry would mean nothing and is far away.
    if (!number || BN_to_ASN1_INTEGER(number.get(), X509_get_serialNumber(certificate.get())) == nullptr ||
        ASN1_TIME_set_string(X509_getm_notBefore(certificate.get()), "20260101000000Z") != 1 ||
        ASN1_TIME_set_string(X509_getm_notAfter(certificate.get()), "20760101000000Z") != 1 ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, kName, -1, -1, 0) != 1 ||
        X509_set_issuer_name(certificate.get(), name) != 1 ||
        X509_set_pubkey(certificate.get(), key.get()) != 1) {
        return failed();
    }
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, certificate.get(), certificate.get(), nullptr, nullptr, 0);
    const std::pair<int, const char*> extensions[] = {
        {NID_key_usage, "critical,digitalSignature"},
        {NID_ext_key_usage, "serverAuth"},
    };
    for (const auto& [nid, value] : extensions) {
        X509_EXTENSION* extension = X509V3_EXT_conf_nid(nullptr, &ctx, nid, value);
        const bool added =
            extension != nullptr && X509_add_ext(certificate.get(), extension, -1) == 1;
        X509_EXTENSION_free(extension);
        if (!added) {
            return failed();
        }
    }
    if (X509_sign(certificate.get(), key.get(), EVP_sha256()) == 0) {
        return failed();
    }
    return identity_of(certificate.get(), key.get());
}

Expected<Identity> load_or_make_identity(const std::filesystem::path& dir)
{
    const std::filesystem::path path = dir / "identity.bin";
    std::string replaced;
    if (const auto held = read_protected(path, kIdentityPurpose); held && *held) {
        auto identity = parse_identity(**held);
        if (identity) {
            return identity;
        }
        replaced = identity.error().message;
    } else if (!held) {
        replaced = held.error().message;
    }
    if (!replaced.empty()) {
        std::filesystem::path aside = path;
        aside += ".unreadable";
        if (!MoveFileExW(path.c_str(), aside.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return std::unexpected(windows_error("moving the unreadable certificate aside"));
        }
    }
    auto identity = make_identity();
    if (!identity) {
        return identity;
    }
    const std::string contents = identity->certificate_pem + identity->private_key_pem;
    if (auto written = write_protected(path, view_of(contents), kIdentityPurpose); !written) {
        return std::unexpected(with_context(written.error(), "keeping the gateway's certificate"));
    }
    identity->replaced = std::move(replaced);
    return identity;
}

}  // namespace revenant::gateway
