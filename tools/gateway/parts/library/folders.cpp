#include "tools/gateway/parts/library/folders.h"

#include <algorithm>
#include <charconv>
#include <exception>
#include <system_error>
#include <utility>

#include "models/recent_recordings.h"
#include "models/recording_folder.h"

namespace revenant::gateway {

namespace fs = std::filesystem;

namespace {

[[nodiscard]] std::string slashed(std::string_view text)
{
    std::string out(text);
    std::ranges::replace(out, '\\', '/');
    return out;
}

[[nodiscard]] char upper(char c)
{
    return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c;
}

// Windows gives these to a device whatever follows a dot, in every folder.
[[nodiscard]] bool device_name(std::string_view name)
{
    std::string stem(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ') {
        stem.pop_back();
    }
    std::ranges::transform(stem, stem.begin(), upper);
    for (const std::string_view device : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}) {
        if (stem == device) {
            return true;
        }
    }
    // COM1 to COM9 and LPT1 to LPT9, for which superscript digits count too.
    if (!stem.starts_with("COM") && !stem.starts_with("LPT")) {
        return false;
    }
    const std::string_view digit = std::string_view(stem).substr(3);
    return (digit.size() == 1 && digit[0] >= '0' && digit[0] <= '9') || digit == "\xC2\xB9" ||
           digit == "\xC2\xB2" || digit == "\xC2\xB3";
}

// `path` without `root` before it and the slash between them. Nothing when it
// is not below it by its text.
[[nodiscard]] std::optional<std::string_view> below(std::string_view root, std::string_view path)
{
    if (path.size() < root.size() ||
        !ui::same_recording_path(root, path.substr(0, root.size()))) {
        return std::nullopt;
    }
    std::string_view rest = path.substr(root.size());
    if (rest.empty() || root.ends_with('/')) {
        return rest;
    }
    if (rest.front() != '/') {
        return std::nullopt;
    }
    return rest.substr(1);
}

}  // namespace

std::optional<fs::path> path_from(std::string_view text)
{
    if (text.empty() || text.contains('\0')) {
        return std::nullopt;
    }
    try {
        return ui::recording_detail::path_of(std::string(text));
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::optional<std::string> text_from(const fs::path& path)
{
    try {
        const std::u8string text = path.generic_u8string();
        return std::string(text.begin(), text.end());
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

bool plain_name(std::string_view name)
{
    constexpr std::string_view kRefused = "/\\:*?\"<>|";
    return !name.empty() && name.size() <= 255 && name.back() != '.' && name.back() != ' ' &&
           std::ranges::none_of(name,
                                [&](char c) {
                                    const auto byte = static_cast<unsigned char>(c);
                                    return byte < 0x20 || byte == 0x7F || kRefused.contains(c);
                                }) &&
           !device_name(name);
}

std::string joined(std::string_view folder, std::string_view name)
{
    std::string out(folder);
    if (!out.ends_with('/')) {
        out += '/';
    }
    return out.append(name);
}

std::optional<std::string> real_folder(const std::string& folder)
{
    const auto path = path_from(folder);
    if (!path || !path->is_absolute()) {
        return std::nullopt;
    }
    std::error_code error;
    const fs::path real = fs::canonical(*path, error);
    if (error || !fs::is_directory(real, error) || error) {
        return std::nullopt;
    }
    return text_from(real);
}

std::optional<PlacedFile> real_file(const std::string& path)
{
    const auto asked = path_from(path);
    if (!asked || !asked->is_absolute()) {
        return std::nullopt;
    }
    std::error_code error;
    if (fs::symlink_status(*asked, error).type() != fs::file_type::regular || error) {
        return std::nullopt;
    }
    const fs::path real = fs::canonical(*asked, error);
    if (error) {
        return std::nullopt;
    }
    const auto text = text_from(real);
    if (!text) {
        return std::nullopt;
    }
    PlacedFile out{ui::recording_folder_of(*text), ui::recording_detail::base_name(*text)};
    if (out.folder.empty() || !plain_name(out.name)) {
        return std::nullopt;
    }
    return out;
}

ui::RecordingFiles files_in(std::string folder)
{
    const auto inside = [folder = std::move(folder)](const std::string& path) {
        const std::string name = ui::recording_detail::base_name(path);
        if (!plain_name(name) ||
            !ui::same_recording_path(ui::recording_folder_of(path), folder)) {
            return false;
        }
        const auto placed = real_file(path);
        return placed && ui::same_recording_path(placed->folder, folder);
    };
    const ui::RecordingFiles disk = ui::disk_recording_files();
    ui::RecordingFiles out;
    out.exists = inside;
    out.size = [inside, disk](const std::string& path) {
        return inside(path) ? disk.size(path) : std::nullopt;
    };
    out.read = [inside, disk](const std::string& path, std::uint64_t offset, std::size_t count) {
        return inside(path) ? disk.read(path, offset, count) : std::vector<std::uint8_t>{};
    };
    return out;
}

std::optional<std::string> path_below(const std::string& root, std::string_view path)
{
    const std::string base = slashed(root);
    std::string asked = slashed(path);
    if (asked.size() > base.size() && asked.ends_with('/')) {
        asked.pop_back();
    }
    const auto rest = below(base, asked);
    if (base.empty() || !rest) {
        return std::nullopt;
    }
    if (rest->empty()) {
        return root;
    }
    for (std::size_t at = 0; at <= rest->size();) {
        const std::size_t slash = std::min(rest->find('/', at), rest->size());
        if (!plain_name(rest->substr(at, slash - at))) {
            return std::nullopt;
        }
        at = slash + 1;
    }

    const std::string out = joined(base, *rest);
    const auto whole = path_from(out);
    const auto from = path_from(base);
    if (!whole || !from || !from->is_absolute()) {
        return std::nullopt;
    }
    std::error_code error;
    const fs::path real = fs::weakly_canonical(*whole, error);
    if (error) {
        return std::nullopt;
    }
    const fs::path real_root = fs::weakly_canonical(*from, error);
    if (error) {
        return std::nullopt;
    }
    const auto real_text = text_from(real);
    const auto root_text = text_from(real_root);
    const auto inside = real_text && root_text ? below(*root_text, *real_text) : std::nullopt;
    if (!inside || inside->empty()) {
        return std::nullopt;
    }
    return out;
}

std::optional<std::string> unescaped(std::string_view text)
{
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '%') {
            out += text[i];
            continue;
        }
        unsigned value = 0;
        const char* const first = text.data() + i + 1;
        if (text.size() - i < 3 ||
            std::from_chars(first, first + 2, value, 16).ptr != first + 2) {
            return std::nullopt;
        }
        out += static_cast<char>(value);
        i += 2;
    }
    return out;
}

}  // namespace revenant::gateway
