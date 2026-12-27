// The paired clients: their public keys, names and own settings.
//
// Kept in devices.bin, protected with DPAPI for the signed-in user. A key is
// not a secret, but whoever can write this file can pair themselves, and the
// names are the user's business.
//
// Thread safe: the pipe's thread and the gateway's loop both use it.

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "tools/gateway/crypto.h"

namespace revenant::gateway {

struct Device {
    std::string id;  // 16 random bytes in base64url, chosen here
    std::string name;
    Bytes key;
    std::int64_t paired_ms = 0;
    std::optional<std::int64_t> last_seen_ms;
    std::string network;  // "lan", "zerotier", or empty before the first use
    std::string address;
    // This client's own values, by setting name, each a JSON value as text.
    std::map<std::string, std::string> settings;
};

// Trims, makes one space of control characters and white space, cuts to
// kMaxDeviceName bytes at a character and repairs bad UTF-8. An empty name becomes "Unnamed device".
[[nodiscard]] std::string clean_device_name(std::string_view name);

class DeviceStore {
public:
    // Reads devices.bin under dir. One that cannot be read is moved aside and
    // the store starts empty, with the reason in `lost`.
    [[nodiscard]] static Expected<std::unique_ptr<DeviceStore>> open(std::filesystem::path dir,
                                                                     std::string* lost = nullptr);

    [[nodiscard]] std::vector<Device> list() const;  // in the order they were paired
    [[nodiscard]] std::optional<Device> find(std::string_view id) const;

    // Every change is on disk before the call returns, or is undone and fails.
    //
    // A key already here keeps its id and its place and gets the new name.
    [[nodiscard]] Expected<Device> pair(ByteView key, std::string_view name, std::int64_t now_ms);
    [[nodiscard]] Expected<std::string> rename(std::string_view id, std::string_view name);
    // Fails when there is no such device.
    [[nodiscard]] Status remove(std::string_view id);
    // value nothing goes back to following the desktop.
    [[nodiscard]] Status set_setting(std::string_view id, const std::string& name,
                                     std::optional<std::string> value);
    // Several at once, all of them or none.
    [[nodiscard]] Status set_settings(
        std::string_view id, const std::map<std::string, std::optional<std::string>>& values);

    // Where and when a device was last seen. Kept in memory at once and on disk
    // with the next change or flush(), so a phone that reconnects all day does
    // not rewrite the file each time.
    void seen(std::string_view id, std::int64_t now_ms, std::string_view network,
              std::string_view address);
    void flush();

    // Called after every change to what list() shows, settings apart, outside
    // the lock, on the thread that made it.
    void on_change(std::function<void()> callback);

private:
    explicit DeviceStore(std::filesystem::path path) : path_(std::move(path)) {}
    [[nodiscard]] Status save_locked();
    void changed();

    std::filesystem::path path_;
    mutable std::mutex mutex_;
    std::vector<Device> devices_;
    bool dirty_ = false;
    std::function<void()> on_change_;
};

}  // namespace revenant::gateway
