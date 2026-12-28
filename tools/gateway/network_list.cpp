#include "tools/gateway/network_list.h"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <system_error>

namespace revenant::gateway {

NetworkList::NetworkList(const std::filesystem::path& state_dir, bool loopback)
    : path_(state_dir / "networks.txt"), loopback_(loopback)
{
}

std::vector<PrivateNetwork> NetworkList::read() const
{
    std::vector<PrivateNetwork> out;
    std::ifstream in(path_);
    for (std::string line; out.size() < kMostNetworks && std::getline(in, line);) {
        const auto parsed = parse_private_network(line, loopback_);
        if (parsed.network && std::ranges::find(out, *parsed.network) == out.end()) {
            out.push_back(*parsed.network);
        }
    }
    std::ranges::sort(out);
    return out;
}

Status NetworkList::add(std::string_view network) const
{
    const ParsedNetwork parsed = parse_private_network(network, loopback_);
    if (!parsed.network) {
        return fail(parsed.problem);
    }
    std::vector<PrivateNetwork> networks = read();
    if (std::ranges::find(networks, *parsed.network) != networks.end()) {
        return {};
    }
    if (networks.size() >= kMostNetworks) {
        return fail("The list is full, at " + std::to_string(kMostNetworks) + " networks.");
    }
    networks.push_back(*parsed.network);
    return write(networks);
}

Status NetworkList::remove(std::string_view network) const
{
    const ParsedNetwork parsed = parse_private_network(network, loopback_);
    if (!parsed.network) {
        return fail(parsed.problem);
    }
    std::vector<PrivateNetwork> networks = read();
    if (std::erase(networks, *parsed.network) == 0) {
        return fail(network_text(*parsed.network) + " is not on the list.");
    }
    return write(networks);
}

Status NetworkList::write(std::span<const PrivateNetwork> networks) const
{
    std::error_code error;
    std::filesystem::create_directories(path_.parent_path(), error);
    // Beside the file and then in its place, so a gateway that reads meanwhile
    // finds the old list or the new one.
    std::filesystem::path made = path_;
    made += ".new";
    {
        std::ofstream out(made, std::ios::trunc);
        for (const PrivateNetwork& network : networks) {
            out << network_text(network) << '\n';
        }
        out.close();
        if (!out) {
            return fail("The list of networks could not be saved.");
        }
    }
    std::filesystem::rename(made, path_, error);
    if (error) {
        std::error_code ignored;
        std::filesystem::remove(made, ignored);
        return fail("The list of networks could not be saved.");
    }
    return {};
}

int networks_command(std::span<const std::string> words, const NetworkList& list)
{
    if (words.empty()) {
        for (const PrivateNetwork& network : list.read()) {
            std::printf("%s\n", network_text(network).c_str());
        }
        std::fflush(stdout);
        return 0;
    }
    const bool add = words[0] == "add";
    if (words.size() != 2 || (!add && words[0] != "remove")) {
        std::fprintf(stderr, "revenant-gateway: networks takes nothing, add NETWORK or remove "
                             "NETWORK\n");
        return 2;
    }
    if (const Status done = add ? list.add(words[1]) : list.remove(words[1]); !done) {
        std::fprintf(stderr, "revenant-gateway: %s\n", done.error().message.c_str());
        return 1;
    }
    return 0;
}

}  // namespace revenant::gateway
