// What an upgrade clears away of the phone's web page. Every case has a folder
// and a registry key of its own: nothing here looks at an install.

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "tools/gateway/web_gateway_removal.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace {

using revenant::gateway::installed_web_gateway;
using revenant::gateway::kWebGatewayRunValue;
using revenant::gateway::remove_web_gateway;
using revenant::gateway::web_page_files;
using revenant::gateway::WebGatewayPlaces;

constexpr wchar_t kOwnSwitch[] = L"Revenant gateway";

void write(const std::filesystem::path& path, std::string_view text = "x")
{
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}

void make_shortcut(const std::filesystem::path& at, const std::filesystem::path& target)
{
    REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
    IShellLinkW* link = nullptr;
    REQUIRE(SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&link))));
    CHECK(SUCCEEDED(link->SetPath(target.c_str())));
    IPersistFile* file = nullptr;
    REQUIRE(SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))));
    CHECK(SUCCEEDED(file->Save(at.c_str(), TRUE)));
    file->Release();
    link->Release();
    CoUninitialize();
}

// An installation as 0.12.0 left it, in a folder and a key named for this case.
struct Install {
    std::filesystem::path root;
    WebGatewayPlaces places;

    explicit Install(std::wstring_view name)
    {
        const std::wstring own =
            std::wstring(name) + L"-" + std::to_wstring(GetCurrentProcessId());
        root = std::filesystem::temp_directory_path() / (L"revenant-removal-" + own);
        std::filesystem::remove_all(root);
        places.install_dir = root / L"Revenant";
        places.shortcut = root / L"Programs" / L"Revenant phone gateway.lnk";
        places.run_root = HKEY_CURRENT_USER;
        places.run_key = L"Software\\Revenant removal test " + own;

        write(places.install_dir / L"revenant-webgate.exe");
        for (const wchar_t* file : web_page_files()) {
            write(places.install_dir / file);
        }
        for (const wchar_t* file : {L"revenant-gateway.exe", L"revenant-engine.exe",
                                    L"revenant-ui.exe", L"LICENSE.txt"}) {
            write(places.install_dir / file);
        }
        std::filesystem::create_directories(places.shortcut.parent_path());
        make_shortcut(places.shortcut, places.install_dir / L"revenant-webgate.exe");
        set(kWebGatewayRunValue,
            L"\"" + (places.install_dir / L"revenant-webgate.exe").wstring() + L"\"");
        set(kOwnSwitch, L"\"" + (places.install_dir / L"revenant-gateway.exe").wstring() + L"\"");
    }

    ~Install()
    {
        RegDeleteTreeW(HKEY_CURRENT_USER, places.run_key.c_str());
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    Install(const Install&) = delete;
    Install& operator=(const Install&) = delete;

    void set(const wchar_t* value, const std::wstring& text) const
    {
        REQUIRE(RegSetKeyValueW(HKEY_CURRENT_USER, places.run_key.c_str(), value, REG_SZ,
                                text.c_str(),
                                static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) ==
                ERROR_SUCCESS);
    }

    [[nodiscard]] bool has(const wchar_t* value) const
    {
        return RegGetValueW(HKEY_CURRENT_USER, places.run_key.c_str(), value, RRF_RT_ANY, nullptr,
                            nullptr, nullptr) == ERROR_SUCCESS;
    }

    // Everything under the install directory, sorted.
    [[nodiscard]] std::vector<std::wstring> left() const
    {
        std::vector<std::wstring> out;
        for (const auto& entry :
             std::filesystem::recursive_directory_iterator(places.install_dir)) {
            out.push_back(entry.path().lexically_relative(places.install_dir).wstring());
        }
        std::ranges::sort(out);
        return out;
    }
};

const std::vector<std::wstring> kKept{L"LICENSE.txt", L"revenant-engine.exe",
                                      L"revenant-gateway.exe", L"revenant-ui.exe"};

}  // namespace

TEST_CASE("an upgrade leaves nothing of the web gateway and everything else", "[gateway][removal]")
{
    const Install install(L"whole");
    CHECK(remove_web_gateway(install.places) == 0);
    CHECK(install.left() == kKept);
    CHECK_FALSE(std::filesystem::exists(install.places.shortcut));
    CHECK_FALSE(install.has(kWebGatewayRunValue));
    // The person's own switch for the gateway that stays.
    CHECK(install.has(kOwnSwitch));

    // The next upgrade finds nothing and says so with success.
    CHECK(remove_web_gateway(install.places) == 0);
    CHECK(install.left() == kKept);
}

TEST_CASE("a fresh install has nothing to remove", "[gateway][removal]")
{
    const Install install(L"fresh");
    std::filesystem::remove_all(install.places.install_dir);
    std::filesystem::remove_all(install.places.shortcut.parent_path());
    RegDeleteTreeW(HKEY_CURRENT_USER, install.places.run_key.c_str());
    CHECK(remove_web_gateway(install.places) == 0);

    WebGatewayPlaces nowhere = install.places;
    nowhere.shortcut.clear();
    CHECK(remove_web_gateway(nowhere) == 0);
}

TEST_CASE("a file somebody put in the web folder stays", "[gateway][removal]")
{
    const Install install(L"added");
    write(install.places.install_dir / L"web" / L"icons" / L"mine.png");
    CHECK(remove_web_gateway(install.places) == 0);
    std::vector<std::wstring> want = kKept;
    want.insert(want.end(), {L"web", L"web\\icons", L"web\\icons\\mine.png"});
    std::ranges::sort(want);
    CHECK(install.left() == want);
}

TEST_CASE("entries of the same name that start something else stay", "[gateway][removal]")
{
    const Install install(L"foreign");
    install.set(kWebGatewayRunValue, L"\"C:\\Tools\\other.exe\" revenant-webgate.exe");
    make_shortcut(install.places.shortcut, install.places.install_dir / L"revenant-ui.exe");
    CHECK(remove_web_gateway(install.places) == 0);
    CHECK(install.has(kWebGatewayRunValue));
    CHECK(std::filesystem::exists(install.places.shortcut));
}

TEST_CASE("a web folder that is a link is not followed", "[gateway][removal]")
{
    const Install install(L"link");
    const auto elsewhere = install.root / L"elsewhere";
    std::filesystem::rename(install.places.install_dir / L"web", elsewhere);
    // A junction, which needs no privilege, made by the shell that has the verb.
    const std::wstring command = L"mklink /J \"" +
                                 (install.places.install_dir / L"web").wstring() + L"\" \"" +
                                 elsewhere.wstring() + L"\" >nul";
    REQUIRE(_wsystem(command.c_str()) == 0);

    CHECK(remove_web_gateway(install.places) == 0);
    CHECK(std::filesystem::exists(elsewhere / L"index.html"));
    CHECK(std::filesystem::exists(elsewhere / L"vendor" / L"opus-decoder.min.js"));
    CHECK(RemoveDirectoryW((install.places.install_dir / L"web").c_str()) != 0);
}

TEST_CASE("a read-only file goes, and one that is held is reported", "[gateway][removal]")
{
    const Install install(L"held");
    const auto page = install.places.install_dir / L"web" / L"index.html";
    REQUIRE(SetFileAttributesW(page.c_str(), FILE_ATTRIBUTE_READONLY) != 0);

    const auto program = install.places.install_dir / L"revenant-webgate.exe";
    const HANDLE held = CreateFileW(program.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    CHECK(remove_web_gateway(install.places) == 1);
    // The rest is gone all the same.
    CHECK_FALSE(std::filesystem::exists(install.places.install_dir / L"web"));
    CHECK_FALSE(install.has(kWebGatewayRunValue));
    CHECK(std::filesystem::exists(program));

    CloseHandle(held);
    CHECK(remove_web_gateway(install.places) == 0);
    CHECK(install.left() == kKept);
}

// Only named here, never removed from.
TEST_CASE("the installed places are the ones the installer wrote", "[gateway][removal]")
{
    const auto places = installed_web_gateway(L"C:\\Somewhere");
    CHECK(places.install_dir == L"C:\\Somewhere");
    CHECK(places.run_root == HKEY_LOCAL_MACHINE);
    CHECK(places.run_key == L"Software\\Microsoft\\Windows\\CurrentVersion\\Run");
    CHECK(places.shortcut.filename() == L"Revenant phone gateway.lnk");
    CHECK(places.shortcut.parent_path().filename() == L"Programs");
    CHECK(std::wstring_view(kWebGatewayRunValue) == L"Revenant phone gateway");
    CHECK(web_page_files().size() == 15);
}
