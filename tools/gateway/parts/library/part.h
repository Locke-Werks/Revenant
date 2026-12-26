// Recordings, and what the engine captured.
//
// Which files a client may open, and which folder it may name, comes from what
// the desktop has stored and from nothing else: the folder of the newest
// recording it opened, those recordings themselves, and its capture folder.

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "core/error.h"
#include "core/launch/engine_command.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

struct LibraryConfig {
    // The desktop's groups `recordings` and `capture`. Empty: DesktopReaders::
    // settings, which on a real desktop does not read these two.
    webgate::DesktopValueReader read;
    // Stores one text in the group `capture`. Empty: captureSettings changes
    // nothing and says so.
    std::function<Status(std::string_view name, const std::string& value)> write;
    // Where the desktop captures when it has stored no folder. Empty: nowhere.
    std::string default_capture_folder;
    // What the engine now running was started with, when the gateway started it.
    std::function<std::optional<launch::CaptureChoice>()> running;
};

// The registry and this user's folders.
[[nodiscard]] LibraryConfig desktop_library();

// The capture an engine is started with. The desktop's settings are read at each
// start, which is how a change comes into force with restartEngine. Any thread.
class EngineCapture {
public:
    // An empty reader is a desktop that has set nothing, so no capture.
    explicit EngineCapture(const LibraryConfig& desktop = {});
    // For the engine about to start.
    [[nodiscard]] launch::CaptureChoice next();
    [[nodiscard]] std::optional<launch::CaptureChoice> running() const;

private:
    webgate::DesktopValueReader read_;
    std::string default_folder_;
    mutable std::mutex mutex_;
    std::optional<launch::CaptureChoice> running_;
};

[[nodiscard]] std::span<const Operation> library_operations();
// With nothing in the config and nothing in DesktopReaders no file is listed, no
// address accepted and no setting changed.
[[nodiscard]] std::unique_ptr<Part> make_library(LibraryConfig config = {});

}  // namespace revenant::gateway
