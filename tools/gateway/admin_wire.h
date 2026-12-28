// What travels on revenant-gateway's local named pipe, between the gateway and
// the desktop's Phones and tablets page.
//
// The pipe is the only way to start a pairing, and the only way to see, rename
// or revoke somebody else's device. It admits the account the gateway runs as
// and nobody else (local_admin.h), so what it carries needs no secret of its
// own.
//
// Compiled into two programs with two C runtimes, the gateway and the Qt
// client, so this header holds names and nothing that links.
//
// SHAPE. One JSON object per line, UTF-8, ended by '\n', at most kMaxAdminLine
// bytes. A request is {"id":n,"op":"...", ...arguments beside them}. A reply is
// {"id":n,"ok":true,"result":{...}} or {"id":n,"ok":false,"error":"<sentence>"}.
// The gateway also sends events, {"event":"...", ...}, to every connection,
// and the first thing on a new connection is a "devices" event.
//
// THE CLIENT SPEAKS FIRST. The gateway can check who a client is only once it
// has read something from it, so nothing is sent, that first event included,
// before the client's first byte. One with nothing to ask sends an empty line.
//
// REQUESTS
//   status     -> {"version", "pid", "port", "computer",
//                  "listening": [{"address","network"}],   network lan|zerotier
//                  "firewall": {"lan": bool, "zerotier": bool|null,
//                               "networks": bool|null, "error"?},
//                  "holder": "<who has the radio>"|null}
//                  "networks": ["10.20.0.0/16"], the further ones that may connect
//                 firewall.zerotier is null when there is no ZeroTier adapter.
//                 firewall.networks says whether the rules reach every one of
//                 "networks", and is null when that is empty. While Windows
//                 Firewall is off nothing in "firewall" is false.
//                 error is there when the rules could not be read.
//   pairStart  -> {"url", "expiresInMs", "hosts": [{"address","network"}]}
//                 Replaces a pairing already showing. The code belongs to this
//                 connection: closing the pipe cancels it, so a desktop that
//                 crashed does not leave a live code behind.
//                 Fails when the gateway listens on no address.
//   pairCancel -> {}
//   list       -> {"items": [device]}
//   rename     {"device","name"}  -> {"device","name"}
//   revoke     {"device"}         -> {}
//   allowNetwork  {"network"}     -> {}   a further private network that may
//   forgetNetwork {"network"}     -> {}   connect, as "10.20.0.0/16". In force at
//                 once and kept. A connection only it let in ends with it.
//
//   device: {"id", "name", "pairedMs", "lastSeenMs"|null, "network"|null,
//            "address"|null, "connected": bool, "controlling": bool}
//   Times are Unix milliseconds. network and address are where it was last seen.
//
// EVENTS
//   devices  {"items":[device]}, on connect and whenever any of it changes
//   pairing  {"state": "paired"|"expired"|"cancelled"|"tooManyTries",
//             "device"?: device}   to the connection that started the pairing,
//            when its code stops being usable. "paired" carries the device.
//   status   {"result": <as the status reply>}, when an address, the firewall
//            answer or the holder changes

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace revenant::gateway {

inline constexpr std::uint16_t kGatewayPort = 17702;

// The value under the user's own Run key that starts the gateway at sign-in. The
// desktop's switch writes it and `revenant-gateway sign-in off` removes it.
inline constexpr wchar_t kRunValue[] = L"Revenant gateway";

inline constexpr std::size_t kMaxAdminLine = 256 * 1024;

// The longest device name kept, in bytes of UTF-8. Longer is cut at a character.
inline constexpr std::size_t kMaxDeviceName = 64;

// The pipe of the gateway in sign-in session `session` serving `port`. Both are
// in the name because pipe names are machine-wide: two people signed in to one
// computer each have a gateway, and a test gateway on another port must never
// answer for the real one.
[[nodiscard]] inline std::wstring admin_pipe_name(std::uint32_t session, std::uint16_t port)
{
    return L"\\\\.\\pipe\\Revenant-gateway-" + std::to_wstring(session) + L"-" +
           std::to_wstring(port);
}

}  // namespace revenant::gateway
