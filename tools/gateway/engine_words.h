// The engine's errors as a client reads them.
//
// The engine writes for whoever develops against it: which call, which layer,
// and why the code is as it is. A client shows one sentence to somebody holding
// it, so each text the engine is known to send has a plain sentence here, and
// one it is not known to send says what could not be done. The engine's own
// text goes to the gateway's log in every case.

#pragma once

#include <string>
#include <string_view>

#include "core/error.h"

namespace revenant::gateway {

// `otherwise` is the sentence for a text that is not known here, such as "The
// engine stopped the sound."; without it the sentence is made from the call that
// failed. An empty text stays empty. A sentence of the gateway's own, with a
// capital and a full stop, is left as it is.
[[nodiscard]] std::string engine_sentence(std::string_view raw, std::string_view otherwise = {});
[[nodiscard]] std::string engine_sentence(const Error& error, std::string_view otherwise = {});

// The gateway's own file, or the desktop's settings, could not be written.
[[nodiscard]] std::string unsaved_sentence(const Error& error);

}  // namespace revenant::gateway
