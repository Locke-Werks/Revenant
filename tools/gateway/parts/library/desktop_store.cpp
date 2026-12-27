// The desktop's stored settings on this machine, which no test may touch.

#include <algorithm>
#include <format>
#include <iterator>
#include <string>
#include <utility>

#include "models/capture_saved.h"
#include "tools/gateway/parts/library/folders.h"
#include "tools/gateway/parts/library/part.h"
#include "tools/gateway/base/display_sync.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <shlobj.h>

namespace revenant::gateway {

namespace {

constexpr const wchar_t* kCaptureKey = L"Software\\Locke Werks\\Revenant\\capture";

// As QSettings stores a text and a flag.
[[nodiscard]] Status write_capture(std::string_view name, const std::string& value)
{
    constexpr std::string_view kNames[] = {ui::kCaptureEnabledLeaf, ui::kCaptureFolderLeaf,
                                           ui::kCaptureRetainLeaf, ui::kCaptureMaxAgeLeaf};
    if (std::ranges::find(kNames, name) == std::end(kNames)) {
        return fail("that is not one of the capture's settings");
    }
    const int size = static_cast<int>(value.size());
    const int needed =
        size == 0 ? 0
                  : MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
    if (size != 0 && needed <= 0) {
        return fail("that setting is not readable text");
    }
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    if (needed > 0) {
        MultiByteToWideChar(CP_UTF8, 0, value.data(), size, wide.data(), needed);
    }
    const std::wstring wide_name(name.begin(), name.end());
    const LSTATUS result = RegSetKeyValueW(
        HKEY_CURRENT_USER, kCaptureKey, wide_name.c_str(), REG_SZ, wide.c_str(),
        static_cast<DWORD>((wide.size() + 1) * sizeof(wchar_t)));
    if (result != ERROR_SUCCESS) {
        return fail(std::format("the desktop's settings could not be written (error {})", result));
    }
    return {};
}

// What the desktop's CaptureSettings::defaultFolderPath() comes to.
[[nodiscard]] std::string default_folder()
{
    std::string out;
    wchar_t* local = nullptr;
    if (SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local) == S_OK) {
        out = text_from(std::filesystem::path(local) / "Locke Werks" / "Revenant" / "capture")
                  .value_or(std::string());
    }
    CoTaskMemFree(local);
    return out;
}

}  // namespace

LibraryConfig desktop_library()
{
    LibraryConfig out;
    out.read = [](std::string_view group, std::string_view name) -> std::optional<std::string> {
        if (group != ui::kCaptureGroup && group != "recordings") {
            return std::nullopt;
        }
        return base::registry_key_reader(group)(name);
    };
    out.write = write_capture;
    out.default_capture_folder = default_folder();
    return out;
}

}  // namespace revenant::gateway
