// The further networks that may connect: what may be listed, and the list itself
// in a folder of the test's own.

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/network_list.h"

namespace {

using namespace revenant::gateway;

struct Folder {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("revenant-gateway-networks-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    ~Folder()
    {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

[[nodiscard]] std::vector<std::string> texts(const NetworkList& list)
{
    std::vector<std::string> out;
    for (const PrivateNetwork& network : list.read()) {
        out.push_back(network_text(network));
    }
    return out;
}

using Texts = std::vector<std::string>;

}  // namespace

TEST_CASE("private networks are taken as they are written", "[gateway][networks]")
{
    for (const char* text :
         {"10.20.0.0/16", "10.0.0.0/10", "10.192.0.0/10", "172.16.0.0/12", "172.31.0.0/16",
          "192.168.0.0/16", "192.168.7.0/24", "100.64.0.0/10", "10.1.2.3/32", "10.1.2.2/31"}) {
        INFO(text);
        const auto parsed = parse_private_network(text);
        REQUIRE(parsed.network.has_value());
        CHECK(network_text(*parsed.network) == text);
        CHECK(parsed.problem.empty());
    }
    CHECK(parse_private_network("  10.20.0.0/16\t").network.has_value());
}

TEST_CASE("everything else is refused with a reason", "[gateway][networks]")
{
    struct Case {
        const char* text;
        const char* reason;
    };
    const std::vector<Case> cases = {
        {"", "like 10.20.0.0/16"},
        {"*", "like 10.20.0.0/16"},
        {"localsubnet", "like 10.20.0.0/16"},
        {"fd00::/8", "like 10.20.0.0/16"},
        {"10.20.0.0 /16", "like 10.20.0.0/16"},
        {"10.20.0.0/16,0.0.0.0/0", "whole number"},
        {"10.20.0.0/", "whole number"},
        {"10.20.0.0/016", "whole number"},
        {"10.20.0.0/33", "whole number"},
        {"10.20.0.0/99999999999999999999", "whole number"},
        {"10.20.0.0/255.255.0.0", "whole number"},
        {"10.20.0.0/-1", "whole number"},
        {"10.20.3.4", "The length is missing"},
        {"0.0.0.0/0", "too wide"},
        {"10.0.0.0/8", "too wide"},
        {"10.0.0.0/9", "too wide"},
        {"172.0.0.0/11", "Only private"},
        {"192.0.0.0/10", "Only private"},
        {"172.32.0.0/16", "Only private"},
        {"192.169.0.0/16", "Only private"},
        {"100.128.0.0/16", "Only private"},
        {"169.254.0.0/16", "Only private"},
        {"127.0.0.0/16", "Only private"},
        {"203.0.113.0/24", "Only private"},
        {"10.20.3.4/16", "The network is 10.20.0.0/16."},
    };
    for (const Case& c : cases) {
        INFO(c.text);
        const auto parsed = parse_private_network(c.text);
        CHECK_FALSE(parsed.network.has_value());
        INFO(parsed.problem);
        CHECK(parsed.problem.find(c.reason) != std::string::npos);
    }
    CHECK(parse_private_network("127.0.0.2/32", true).network.has_value());
    CHECK_FALSE(parse_private_network("203.0.113.0/24", true).network.has_value());
}

TEST_CASE("the list is kept, and empty until somebody adds to it", "[gateway][networks]")
{
    const Folder folder;
    const NetworkList list(folder.path);
    CHECK(list.read().empty());
    REQUIRE(list.add("192.168.7.0/24"));
    REQUIRE(list.add("10.20.0.0/16"));
    REQUIRE(list.add("10.20.0.0/16"));
    CHECK(texts(NetworkList(folder.path)) == Texts{"10.20.0.0/16", "192.168.7.0/24"});

    CHECK_FALSE(list.add("0.0.0.0/0"));
    CHECK_FALSE(list.remove("10.21.0.0/16"));
    CHECK(list.read().size() == 2);

    REQUIRE(list.remove("192.168.7.0/24"));
    REQUIRE(list.remove("10.20.0.0/16"));
    CHECK(list.read().empty());

    for (std::size_t i = 0; i < kMostNetworks; ++i) {
        REQUIRE(list.add("10.20." + std::to_string(i) + ".0/24"));
    }
    CHECK_FALSE(list.add("10.21.0.0/24"));
    CHECK(list.read().size() == kMostNetworks);
}

TEST_CASE("a file changed by hand lists nothing that could not be added", "[gateway][networks]")
{
    const Folder folder;
    std::filesystem::create_directories(folder.path);
    std::ofstream(folder.path / "networks.txt")
        << "0.0.0.0/0\n\n203.0.113.0/24\n10.20.0.0/16\n127.0.0.2/32\nnonsense\n10.20.0.0/16\n";
    CHECK(texts(NetworkList(folder.path)) == Texts{"10.20.0.0/16"});
}

TEST_CASE("the networks command's exit codes", "[gateway][networks]")
{
    const Folder folder;
    const NetworkList list(folder.path);
    const auto run = [&](const Texts& words) { return networks_command(words, list); };
    CHECK(run({}) == 0);
    CHECK(run({"add", "10.20.0.0/16"}) == 0);
    CHECK(texts(list) == Texts{"10.20.0.0/16"});
    CHECK(run({"add", "203.0.113.0/24"}) == 1);
    CHECK(run({"remove", "10.21.0.0/16"}) == 1);
    CHECK(run({"add"}) == 2);
    CHECK(run({"clear", "10.20.0.0/16"}) == 2);
    CHECK(run({"add", "10.21.0.0/16", "10.22.0.0/16"}) == 2);
    CHECK(texts(list) == Texts{"10.20.0.0/16"});
    CHECK(run({"remove", "10.20.0.0/16"}) == 0);
    CHECK(list.read().empty());
}
