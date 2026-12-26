// Vocoders and plugins, as the engine found them, and whether plugins may open
// receivers.

#pragma once

#include <memory>
#include <span>
#include <string>

#include "tools/gateway/part.h"

namespace revenant::gateway {

[[nodiscard]] std::span<const Operation> plugins_operations();
[[nodiscard]] std::unique_ptr<Part> make_plugins();

[[nodiscard]] std::string vocoders_json(const rpc::VocoderPlugins& found);
[[nodiscard]] std::string plugins_json(const rpc::EnginePlugins& found);
[[nodiscard]] std::string plugin_receivers_json(bool allowed);

}  // namespace revenant::gateway
