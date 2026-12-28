// Answers the desktop's Phones and tablets page over the local pipe.
// admin_wire.h has what is asked and what comes back.
//
// The pipe calls on its own thread. Everything is brought to the gateway's loop
// first, so all of the state here belongs to the loop.

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "tools/gateway/devices.h"
#include "tools/gateway/firewall.h"
#include "tools/gateway/hub.h"
#include "tools/gateway/local_admin.h"
#include "tools/gateway/opening.h"
#include "tools/gateway/worker.h"

namespace revenant::gateway {

struct FirewallAnswer {
    FirewallState state;
    std::string error;
    friend bool operator==(const FirewallAnswer&, const FirewallAnswer&) = default;
};

struct PhonesConfig {
    std::string version;
    std::string computer;
    Digest fingerprint{};
    std::function<std::vector<ListenAddress>()> listening;
    std::function<std::uint16_t()> port;
    // Reads the firewall's rules somewhere else and then calls set_firewall()
    // on the loop, whether or not they changed.
    std::function<void()> read_firewall;
    // The further networks that may connect, and adding or removing one. The
    // error is a sentence for the user.
    std::function<std::vector<PrivateNetwork>()> networks;
    std::function<Status(bool add, const std::string& network)> change_network;
};

class Phones final : public AdminHandler {
public:
    using Send = std::function<void(AdminClientId, std::string)>;

    Phones(PhonesConfig config, DeviceStore& devices, PairingCode& code, Hub& hub, Loop& loop,
           Send send);

    // ---- AdminHandler, on the pipe's thread
    void connected(AdminClientId client) override;
    void line(AdminClientId client, std::string_view text) override;
    void disconnected(AdminClientId client) override;

    // ---- The loop's
    void set_firewall(FirewallAnswer answer);
    // Something status or the device list shows may be different.
    void changed();
    void paired(const Device& device);
    // Notices a code that ran out. A few times a second.
    void tick();

private:
    void answer(AdminClientId client, std::string_view text);
    [[nodiscard]] Answer<std::string> run(AdminClientId client, const std::string& op,
                                          const base::Command& args);
    [[nodiscard]] std::string status() const;
    [[nodiscard]] std::string device(const Device& d) const;
    [[nodiscard]] std::string items() const;
    void send_all(const std::string& text);
    void pairing_over(std::string_view state, const std::string& device_json = {});

    PhonesConfig config_;
    DeviceStore& devices_;
    PairingCode& code_;
    Hub& hub_;
    Loop& loop_;
    Send send_;

    std::set<AdminClientId> clients_;
    std::optional<AdminClientId> pairing_for_;
    FirewallAnswer firewall_;
    // Waiting for the firewall to be read: who asked, and the request's id.
    std::vector<std::pair<AdminClientId, std::uint64_t>> asked_status_;
    std::string sent_status_;
    std::string sent_items_;
};

}  // namespace revenant::gateway
