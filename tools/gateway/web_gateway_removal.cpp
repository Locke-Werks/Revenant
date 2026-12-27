#include "tools/gateway/web_gateway_removal.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <optional>
#include <string_view>
#include <vector>

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "tools/gateway/base/host.h"

namespace revenant::gateway {

namespace {

constexpr const wchar_t* kFiles[] = {
    L"web\\app.css",
    L"web\\app.js",
    L"web\\index.html",
    L"web\\manifest.webmanifest",
    L"web\\sw.js",
    L"web\\worklet.js",
    L"web\\icons\\apple-touch-icon.png",
    L"web\\icons\\icon-192.png",
    L"web\\icons\\icon-512.png",
    L"web\\splash\\splash-1170x2532.png",
    L"web\\splash\\splash-1179x2556.png",
    L"web\\splash\\splash-1206x2622.png",
    L"web\\splash\\splash-1290x2796.png",
    L"web\\splash\\splash-1320x2868.png",
    L"web\\vendor\\opus-decoder.min.js",
};

// Inner folders first, so the outer one is empty when its turn comes.
constexpr const wchar_t* kFolders[] = {L"web\\icons", L"web\\splash", L"web\\vendor", L"web"};

enum class Removal { Gone, Absent, Kept, Failed };

[[nodiscard]] bool missing(DWORD error)
{
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

[[nodiscard]] Removal failed(const wchar_t* what, const std::wstring& name, DWORD error)
{
    std::printf("remove-web-gateway: %ls %ls could not be removed (%lu)\n", what, name.c_str(),
                error);
    return Removal::Failed;
}

// A folder that is itself a link leads somewhere no installer made.
[[nodiscard]] bool is_plain_folder(const std::filesystem::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
           (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
           (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

// Every folder between the install directory and this file.
[[nodiscard]] bool reached_without_links(const std::filesystem::path& root,
                                         const std::filesystem::path& relative)
{
    std::filesystem::path at = root;
    for (const auto& part : relative.parent_path()) {
        at /= part;
        if (!is_plain_folder(at)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Removal remove_file(const std::filesystem::path& path)
{
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        return missing(error) ? Removal::Absent : failed(L"file", path.wstring(), error);
    }
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return Removal::Kept;
    }
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0) {
        SetFileAttributesW(path.c_str(), attributes & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    }
    // A program that has just exited can be held for a moment by whatever scans
    // it, so a refusal is tried again before it counts.
    DWORD error = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (DeleteFileW(path.c_str()) != 0) {
            return Removal::Gone;
        }
        error = GetLastError();
        if (missing(error)) {
            return Removal::Gone;
        }
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) {
            break;
        }
        Sleep(100);
    }
    return failed(L"file", path.wstring(), error);
}

[[nodiscard]] Removal remove_folder(const std::filesystem::path& path)
{
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && missing(GetLastError())) {
        return Removal::Absent;
    }
    if (is_plain_folder(path)) {
        if (RemoveDirectoryW(path.c_str()) != 0) {
            return Removal::Gone;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_DIR_NOT_EMPTY) {
            return failed(L"folder", path.wstring(), error);
        }
    }
    std::printf("remove-web-gateway: %ls is kept, since it holds something the installer did "
                "not put there\n",
                path.c_str());
    return Removal::Kept;
}

[[nodiscard]] bool same_name(std::wstring_view a, std::wstring_view b)
{
    return std::ranges::equal(a, b, [](wchar_t x, wchar_t y) {
        return std::towlower(x) == std::towlower(y);
    });
}

// What a shortcut starts, or nothing when it cannot be read.
[[nodiscard]] std::optional<std::filesystem::path> target_of(const std::filesystem::path& shortcut)
{
    const HRESULT entered = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::optional<std::filesystem::path> out;
    IShellLinkW* link = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&link)))) {
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
            std::wstring buffer(32768, L'\0');
            if (SUCCEEDED(file->Load(shortcut.c_str(), STGM_READ)) &&
                link->GetPath(buffer.data(), static_cast<int>(buffer.size()), nullptr,
                              SLGP_RAWPATH) == S_OK) {
                buffer.resize(wcsnlen(buffer.data(), buffer.size()));
                out = buffer;
            }
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(entered)) {
        CoUninitialize();
    }
    return out;
}

[[nodiscard]] Removal remove_shortcut(const std::filesystem::path& shortcut)
{
    if (shortcut.empty()) {
        return Removal::Absent;
    }
    if (GetFileAttributesW(shortcut.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        return missing(error) ? Removal::Absent : failed(L"shortcut", shortcut.wstring(), error);
    }
    const auto target = target_of(shortcut);
    if (!target || !same_name(target->filename().wstring(), base::kWebGatewayImage)) {
        std::printf("remove-web-gateway: %ls is kept, since it does not start %ls\n",
                    shortcut.c_str(), base::kWebGatewayImage.data());
        return Removal::Kept;
    }
    return remove_file(shortcut);
}

// The program a Run value starts: what is in quotes, or all of it.
[[nodiscard]] std::filesystem::path program_of(std::wstring_view command)
{
    if (command.starts_with(L'"')) {
        command.remove_prefix(1);
        command = command.substr(0, command.find(L'"'));
    }
    return std::filesystem::path(command);
}

[[nodiscard]] Removal remove_run_value(HKEY root, const std::wstring& key)
{
    HKEY run = nullptr;
    LSTATUS status = RegOpenKeyExW(root, key.c_str(), 0,
                                   KEY_QUERY_VALUE | KEY_SET_VALUE | KEY_WOW64_64KEY, &run);
    if (status == ERROR_FILE_NOT_FOUND) {
        return Removal::Absent;
    }
    if (status != ERROR_SUCCESS) {
        return failed(L"the entry at sign-in", kWebGatewayRunValue, static_cast<DWORD>(status));
    }

    Removal out = Removal::Kept;
    constexpr DWORD kText = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    DWORD bytes = 0;
    status = RegGetValueW(run, nullptr, kWebGatewayRunValue, kText, nullptr, nullptr, &bytes);
    if (status == ERROR_FILE_NOT_FOUND) {
        out = Removal::Absent;
    } else if (status == ERROR_SUCCESS) {
        std::wstring command(bytes / sizeof(wchar_t) + 1, L'\0');
        bytes = static_cast<DWORD>(command.size() * sizeof(wchar_t));
        status = RegGetValueW(run, nullptr, kWebGatewayRunValue, kText, nullptr, command.data(),
                              &bytes);
        command.resize(wcsnlen(command.data(), command.size()));
        if (status == ERROR_SUCCESS &&
            same_name(program_of(command).filename().wstring(), base::kWebGatewayImage)) {
            status = RegDeleteValueW(run, kWebGatewayRunValue);
            out = status == ERROR_SUCCESS
                      ? Removal::Gone
                      : failed(L"the entry at sign-in", kWebGatewayRunValue,
                               static_cast<DWORD>(status));
        }
    }
    RegCloseKey(run);
    if (out == Removal::Kept) {
        std::printf("remove-web-gateway: the entry at sign-in is kept, since it does not start "
                    "%ls\n",
                    base::kWebGatewayImage.data());
    }
    return out;
}

}  // namespace

WebGatewayPlaces installed_web_gateway(const std::filesystem::path& install_dir)
{
    WebGatewayPlaces out;
    out.install_dir = install_dir;
    out.run_root = HKEY_LOCAL_MACHINE;
    out.run_key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    PWSTR programs = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_CommonPrograms, 0, nullptr, &programs))) {
        out.shortcut = std::filesystem::path(programs) / L"Revenant phone gateway.lnk";
    }
    CoTaskMemFree(programs);
    return out;
}

std::span<const wchar_t* const> web_page_files() { return kFiles; }

int remove_web_gateway(const WebGatewayPlaces& places)
{
    int gone = 0;
    int failures = 0;
    const auto count = [&](Removal result) {
        gone += result == Removal::Gone ? 1 : 0;
        failures += result == Removal::Failed ? 1 : 0;
    };

    // What starts the program goes before the program, so a removal that stops
    // half way leaves no entry pointing at nothing.
    count(remove_run_value(places.run_root, places.run_key));
    count(remove_shortcut(places.shortcut));
    count(remove_file(places.install_dir / base::kWebGatewayImage));
    for (const wchar_t* file : kFiles) {
        if (reached_without_links(places.install_dir, file)) {
            count(remove_file(places.install_dir / file));
        }
    }
    for (const wchar_t* folder : kFolders) {
        if (reached_without_links(places.install_dir, folder)) {
            count(remove_folder(places.install_dir / folder));
        }
    }

    std::printf("remove-web-gateway: %d removed, %d could not be\n", gone, failures);
    return failures == 0 ? 0 : 1;
}

}  // namespace revenant::gateway
