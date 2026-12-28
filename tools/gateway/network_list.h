// The list of further private networks that may connect: networks.txt in the
// gateway's state directory, one to a line, and the command that changes it.
//
// It belongs to the user the gateway runs as, like the paired devices, and
// needs no administrator. THE FIREWALL RULE IS NOT WRITTEN FROM THIS FILE. The
// rule is written elevated, by the installer among others, and any program of
// this user can write the file. firewall.h says where a rule gets its networks.
//
// Whatever is in the file, only what parse_private_network() takes counts. With
// `loopback`, which is for a gateway that listens on 127.0.0.1 and nothing else,
// networks inside 127.0.0.0/8 are taken as well, so a test can be in one.

#pragma once

#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/error.h"
#include "tools/gateway/private_network.h"

namespace revenant::gateway {

class NetworkList {
public:
    explicit NetworkList(const std::filesystem::path& state_dir, bool loopback = false);

    // Sorted and each once. Empty when nothing was ever listed or the file
    // cannot be read, which lets nobody further in.
    [[nodiscard]] std::vector<PrivateNetwork> read() const;

    // The error is a sentence for the user. Adding one that is there succeeds.
    [[nodiscard]] Status add(std::string_view network) const;
    [[nodiscard]] Status remove(std::string_view network) const;

private:
    [[nodiscard]] Status write(std::span<const PrivateNetwork> networks) const;

    std::filesystem::path path_;
    bool loopback_;
};

// `revenant-gateway networks [add|remove NETWORK]`, given what follows
// "networks". With nothing it prints the list. 0 on success, 1 with a sentence
// on stderr, 2 for words it does not know.
[[nodiscard]] int networks_command(std::span<const std::string> words, const NetworkList& list);

}  // namespace revenant::gateway
