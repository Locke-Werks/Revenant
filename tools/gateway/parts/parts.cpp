#include "tools/gateway/parts/parts.h"

#include <utility>

#include "tools/gateway/parts/bursts/part.h"
#include "tools/gateway/parts/controls/part.h"
#include "tools/gateway/parts/decoders/part.h"
#include "tools/gateway/parts/images/part.h"
#include "tools/gateway/parts/library/part.h"
#include "tools/gateway/parts/memories/part.h"
#include "tools/gateway/parts/plugins/part.h"
#include "tools/gateway/parts/rds/part.h"
#include "tools/gateway/parts/replay/part.h"
#include "tools/gateway/parts/speech/part.h"
#include "tools/gateway/parts/tuning/part.h"
#include "tools/gateway/parts/voice/part.h"

namespace revenant::gateway {

Parts make_parts(LibraryConfig library, MemoriesConfig memories)
{
    Parts parts;
    parts.push_back(make_controls());
    parts.push_back(make_tuning());
    parts.push_back(make_speech());
    parts.push_back(make_decoders());
    parts.push_back(make_rds());
    parts.push_back(make_images());
    parts.push_back(make_bursts());
    parts.push_back(make_voice());
    parts.push_back(make_library(std::move(library)));
    parts.push_back(make_replay());
    parts.push_back(make_memories(std::move(memories)));
    parts.push_back(make_plugins());
    return parts;
}

std::vector<Operation> part_operations()
{
    std::vector<Operation> out;
    for (const std::span<const Operation> some : {
        controls_operations(),
        tuning_operations(),
        speech_operations(),
        decoders_operations(),
        rds_operations(),
        images_operations(),
        bursts_operations(),
        voice_operations(),
        library_operations(),
        replay_operations(),
        memories_operations(),
        plugins_operations(),
         }) {
        out.insert(out.end(), some.begin(), some.end());
    }
    return out;
}

}  // namespace revenant::gateway
