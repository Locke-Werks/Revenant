#include "tests/gateway/support/cases.h"

#include "tools/gateway/parts/plugins/part.h"

namespace revenant::gateway::fixtures {

void add_plugins(Cases& cases)
{
    rpc::VocoderPlugins vocoders;
    vocoders.scanned = true;
    vocoders.directory = R"(C:\Program Files\Revenant\vocoders)";
    vocoders.directory_present = true;
    vocoders.status = R"(1 vocoder(s) from C:\Program Files\Revenant\vocoders: dmr-example)";
    vocoders.files = {{.file = "example.dll",
                       .loaded = true,
                       .refusal = "none",
                       .detail = "example.dll loaded, ABI 1, offering dmr-example",
                       .offers = {{.name = "dmr-example",
                                   .kind = "bits",
                                   .bit_count = 72,
                                   .pcm_frames = 160,
                                   .sample_rate = 8'000,
                                   .modes = {"dmr"}}}}};
    cases.valid("listVocoders", "{}", vocoders_json(vocoders));

    rpc::EnginePlugins plugins;
    plugins.scanned = true;
    plugins.directory = R"(C:\Program Files\Revenant\plugins)";
    plugins.directory_present = true;
    plugins.status = R"(1 engine plugin(s) from C:\Program Files\Revenant\plugins: tracker)";
    plugins.files = {{.file = "tracker.dll",
                      .loaded = true,
                      .running = true,
                      .refusal = "none",
                      .detail = "tracker loaded from tracker.dll, ABI 1, version 1.2",
                      .name = "tracker",
                      .version = "1.2"},
                     {.file = "other.dll",
                      .refusal = "load-failed",
                      .detail = "other.dll did not load: Windows error 126"}};
    cases.valid("listPlugins", "{}", plugins_json(plugins));

    cases.valid("setPluginReceivers", R"({"allowed":false})", plugin_receivers_json(false));
    cases.invalid("setPluginReceivers of nothing", "setPluginReceivers", "{}");
    cases.invalid("setPluginReceivers of a number", "setPluginReceivers", R"({"allowed":1})");
}

}  // namespace revenant::gateway::fixtures
