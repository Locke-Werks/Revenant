// Stored frequencies and scan lists, shared with the desktop: one file, which
// either of them may write. ui/models/memory_file.h has the rules for that.

#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "models/memory_file.h"
#include "tools/gateway/part.h"

namespace revenant::gateway {

struct MemoriesConfig {
    // ui::default_memory_path() is the desktop's. Empty shares nothing: the list
    // is empty, cannot be written and says so.
    std::filesystem::path path;
    // For tests: makes a write fail.
    ui::MemoryWriteHook step;
    // One line for the gateway's log.
    std::function<void(const std::string&)> log;
};

[[nodiscard]] std::span<const Operation> memories_operations();
[[nodiscard]] std::unique_ptr<Part> make_memories(MemoriesConfig config = {});

}  // namespace revenant::gateway
