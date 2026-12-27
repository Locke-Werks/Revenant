#include "tools/gateway/devices.h"

#include <algorithm>
#include <system_error>
#include <utility>

#include <capnp/compat/json.h>
#include <capnp/message.h>
#include <kj/exception.h>
#include <kj/string.h>

#include "tools/gateway/admin_wire.h"
#include "tools/webgate/protocol.h"

namespace revenant::gateway {

namespace {

using capnp::JsonValue;
using webgate::JsonObject;

constexpr std::string_view kPurpose = "devices";
constexpr std::size_t kIdBytes = 16;

// The length of the UTF-8 character starting at `at`, 0 when it is not one.
[[nodiscard]] std::size_t character_at(std::string_view text, std::size_t at)
{
    const auto byte = [&](std::size_t i) { return static_cast<unsigned char>(text[i]); };
    const unsigned char first = byte(at);
    if (first < 0x80) {
        return 1;
    }
    const std::size_t length = first >= 0xF0 && first <= 0xF4   ? 4
                               : first >= 0xE0 && first <= 0xEF ? 3
                               : first >= 0xC2 && first <= 0xDF ? 2
                                                                : 0;
    if (length == 0 || at + length > text.size()) {
        return 0;
    }
    for (std::size_t i = 1; i < length; ++i) {
        if ((byte(at + i) & 0xC0) != 0x80) {
            return 0;
        }
    }
    // Overlong forms, surrogates and past the last code point.
    const unsigned char second = byte(at + 1);
    if ((first == 0xE0 && second < 0xA0) || (first == 0xED && second > 0x9F) ||
        (first == 0xF0 && second < 0x90) || (first == 0xF4 && second > 0x8F)) {
        return 0;
    }
    return length;
}

[[nodiscard]] std::string to_json(const std::vector<Device>& devices)
{
    std::string items = "[";
    for (const Device& d : devices) {
        if (items.size() > 1) {
            items += ',';
        }
        std::string settings = "{";
        for (const auto& [name, value] : d.settings) {
            settings += (settings.size() > 1 ? "," : "") + webgate::json_string(name) + ":" + value;
        }
        settings += '}';
        JsonObject o;
        o.add_string("id", d.id)
            .add_string("name", d.name)
            .add_string("key", base64(d.key))
            .add_i64("pairedMs", d.paired_ms);
        if (d.last_seen_ms) {
            o.add_i64("lastSeenMs", *d.last_seen_ms);
        }
        o.add_string("network", d.network)
            .add_string("address", d.address)
            .add_raw("settings", settings);
        items += o.str();
    }
    items += ']';
    return JsonObject().add_u64("version", 1).add_raw("devices", items).str();
}

[[nodiscard]] Expected<std::vector<Device>> from_json(const Bytes& contents)
{
    try {
        capnp::MallocMessageBuilder message;
        capnp::JsonCodec codec;
        const auto root = message.initRoot<JsonValue>();
        codec.decodeRaw(
            kj::arrayPtr(reinterpret_cast<const char*>(contents.data()), contents.size()), root);
        const auto text = [](JsonValue::Reader v) {
            const auto s = v.getString();
            return std::string(s.begin(), s.size());
        };
        std::vector<Device> out;
        for (const auto member : root.asReader().getObject()) {
            if (member.getName() != "devices") {
                continue;
            }
            for (const auto item : member.getValue().getArray()) {
                Device d;
                for (const auto f : item.getObject()) {
                    const auto name = f.getName();
                    const auto value = f.getValue();
                    if (name == "id") {
                        d.id = text(value);
                    } else if (name == "name") {
                        d.name = text(value);
                    } else if (name == "key") {
                        d.key = from_base64(text(value)).value_or(Bytes());
                    } else if (name == "pairedMs") {
                        d.paired_ms = static_cast<std::int64_t>(value.getNumber());
                    } else if (name == "lastSeenMs") {
                        d.last_seen_ms = static_cast<std::int64_t>(value.getNumber());
                    } else if (name == "network") {
                        d.network = text(value);
                    } else if (name == "address") {
                        d.address = text(value);
                    } else if (name == "settings") {
                        for (const auto s : value.getObject()) {
                            const kj::String raw = codec.encodeRaw(s.getValue());
                            d.settings[std::string(s.getName().begin(), s.getName().size())] =
                                std::string(raw.begin(), raw.size());
                        }
                    }
                }
                if (d.id.empty() || !valid_public_key(d.key)) {
                    return fail("the device list holds an entry without a key");
                }
                out.push_back(std::move(d));
            }
        }
        return out;
    } catch (const kj::Exception&) {
        return fail("the device list is not in a form this version reads");
    }
}

}  // namespace

std::string clean_device_name(std::string_view name)
{
    std::string out;
    bool space = false;
    for (std::size_t i = 0; i < name.size();) {
        const std::size_t length = character_at(name, i);
        const std::string_view character = length == 0 ? std::string_view("\xEF\xBF\xBD")
                                                       : name.substr(i, length);
        i += length == 0 ? 1 : length;
        const auto first = static_cast<unsigned char>(character[0]);
        // C0, DEL and C1 controls, and white space run together.
        const bool control = first < 0x20 || first == 0x7F ||
                             (first == 0xC2 && static_cast<unsigned char>(character[1]) < 0xA0);
        if (control || character == " ") {
            space = !out.empty();
            continue;
        }
        if (out.size() + character.size() + (space ? 1 : 0) > kMaxDeviceName) {
            break;
        }
        if (space) {
            out += ' ';
            space = false;
        }
        out += character;
    }
    return out.empty() ? "Unnamed device" : out;
}

Expected<std::unique_ptr<DeviceStore>> DeviceStore::open(std::filesystem::path dir,
                                                         std::string* lost)
{
    const std::filesystem::path path = dir / "devices.bin";
    std::unique_ptr<DeviceStore> store(new DeviceStore(path));
    std::string why;
    if (const auto held = read_protected(path, kPurpose); !held) {
        why = held.error().message;
    } else if (*held) {
        if (auto devices = from_json(**held)) {
            store->devices_ = std::move(*devices);
        } else {
            why = devices.error().message;
        }
    }
    if (!why.empty()) {
        std::filesystem::path aside = path;
        aside += ".unreadable";
        std::error_code ec;
        std::filesystem::rename(path, aside, ec);
        if (ec) {
            return fail("the device list cannot be read (" + why + ") or moved aside: " +
                        ec.message());
        }
        if (lost != nullptr) {
            *lost = why;
        }
    }
    return store;
}

std::vector<Device> DeviceStore::list() const
{
    const std::lock_guard lock(mutex_);
    return devices_;
}

std::optional<Device> DeviceStore::find(std::string_view id) const
{
    const std::lock_guard lock(mutex_);
    const auto it = std::ranges::find(devices_, id, &Device::id);
    return it == devices_.end() ? std::nullopt : std::optional(*it);
}

Status DeviceStore::save_locked()
{
    const std::string json = to_json(devices_);
    auto written = write_protected(
        path_, {reinterpret_cast<const std::uint8_t*>(json.data()), json.size()}, kPurpose);
    if (!written) {
        return std::unexpected(with_context(written.error(), "keeping the device list"));
    }
    dirty_ = false;
    return {};
}

void DeviceStore::changed()
{
    std::function<void()> callback;
    {
        const std::lock_guard lock(mutex_);
        callback = on_change_;
    }
    if (callback) {
        callback();
    }
}

Expected<Device> DeviceStore::pair(ByteView key, std::string_view name, std::int64_t now_ms)
{
    Device out;
    {
        const std::lock_guard lock(mutex_);
        const std::vector<Device> before = devices_;
        auto it = std::ranges::find_if(
            devices_, [&](const Device& d) { return constant_time_equal(d.key, key); });
        if (it == devices_.end()) {
            Device fresh;
            fresh.id = base64url(random_bytes(kIdBytes));
            fresh.key.assign(key.begin(), key.end());
            devices_.push_back(std::move(fresh));
            it = std::prev(devices_.end());
        }
        it->name = clean_device_name(name);
        it->paired_ms = now_ms;
        out = *it;
        if (auto saved = save_locked(); !saved) {
            devices_ = before;
            return std::unexpected(saved.error());
        }
    }
    changed();
    return out;
}

Expected<std::string> DeviceStore::rename(std::string_view id, std::string_view name)
{
    const std::string cleaned = clean_device_name(name);
    {
        const std::lock_guard lock(mutex_);
        const auto it = std::ranges::find(devices_, id, &Device::id);
        if (it == devices_.end()) {
            return fail("There is no such device.");
        }
        const std::string before = std::exchange(it->name, cleaned);
        if (auto saved = save_locked(); !saved) {
            it->name = before;
            return std::unexpected(saved.error());
        }
    }
    changed();
    return cleaned;
}

Status DeviceStore::remove(std::string_view id)
{
    {
        const std::lock_guard lock(mutex_);
        const auto it = std::ranges::find(devices_, id, &Device::id);
        if (it == devices_.end()) {
            return fail("There is no such device.");
        }
        const std::vector<Device> before = devices_;
        devices_.erase(it);
        if (auto saved = save_locked(); !saved) {
            devices_ = before;
            return saved;
        }
    }
    changed();
    return {};
}

Status DeviceStore::set_setting(std::string_view id, const std::string& name,
                                std::optional<std::string> value)
{
    return set_settings(id, {{name, std::move(value)}});
}

Status DeviceStore::set_settings(std::string_view id,
                                 const std::map<std::string, std::optional<std::string>>& values)
{
    const std::lock_guard lock(mutex_);
    const auto it = std::ranges::find(devices_, id, &Device::id);
    if (it == devices_.end()) {
        return fail("There is no such device.");
    }
    const auto before = it->settings;
    for (const auto& [name, value] : values) {
        if (value) {
            it->settings[name] = *value;
        } else {
            it->settings.erase(name);
        }
    }
    if (it->settings == before) {
        return {};
    }
    if (auto saved = save_locked(); !saved) {
        it->settings = before;
        return saved;
    }
    return {};
}

void DeviceStore::seen(std::string_view id, std::int64_t now_ms, std::string_view network,
                       std::string_view address)
{
    {
        const std::lock_guard lock(mutex_);
        const auto it = std::ranges::find(devices_, id, &Device::id);
        if (it == devices_.end()) {
            return;
        }
        it->last_seen_ms = now_ms;
        it->network = network;
        it->address = address;
        dirty_ = true;
    }
    changed();
}

void DeviceStore::flush()
{
    const std::lock_guard lock(mutex_);
    if (dirty_) {
        // What is lost when this fails is when a device was last seen, and the
        // next change writes it again.
        static_cast<void>(save_locked());
    }
}

void DeviceStore::on_change(std::function<void()> callback)
{
    const std::lock_guard lock(mutex_);
    on_change_ = std::move(callback);
}

}  // namespace revenant::gateway
