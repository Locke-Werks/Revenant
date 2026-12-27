// What installs up to 0.12.0 leave behind of the phone's web page.
//
// Forge does not read the previous version's manifest on an upgrade: it writes
// the new payload over the old and keeps the rest, and the manifest it saves no
// longer names that rest, so an uninstall would not find it either. The
// installer's last hook therefore runs `revenant-gateway remove-web-gateway`.
//
// It removes what those installers put there, by name, and nothing else: a file
// somebody added to the web folder stays, and the folder with it, and an entry
// that starts some other program stays.

#pragma once

#include <filesystem>
#include <span>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace revenant::gateway {

inline constexpr wchar_t kWebGatewayRunValue[] = L"Revenant phone gateway";

// Where to look, so a test can name a folder and a key of its own.
struct WebGatewayPlaces {
    std::filesystem::path install_dir;
    // The Start menu entry; empty when Windows would not say where that is.
    std::filesystem::path shortcut;
    HKEY run_root = nullptr;
    std::wstring run_key;
};

// The places a machine-wide install used.
[[nodiscard]] WebGatewayPlaces installed_web_gateway(const std::filesystem::path& install_dir);

// The web page's files, relative to the install directory. Every version that
// had the page shipped these and no others.
[[nodiscard]] std::span<const wchar_t* const> web_page_files();

// 0 when nothing of it is left or nothing was there, 1 when something could not
// be removed. Says on stdout what it did.
[[nodiscard]] int remove_web_gateway(const WebGatewayPlaces& places);

}  // namespace revenant::gateway
