#include "tools/gateway/parts/plugins/part.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>
#include <vector>

#include "tools/gateway/parts/rds/plain_text.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr std::string_view kKeptAllowed = "plugins:receivers";
constexpr auto kRetry = 5s;

constexpr std::size_t kMostFiles = 64;
constexpr std::size_t kMostOffers = 32;
constexpr std::size_t kMostModes = 16;
constexpr std::size_t kMostName = 260;
constexpr std::size_t kMostSentence = 1'000;
constexpr std::size_t kMostPath = 1'024;

constexpr Argument kAllowed[] = {{"allowed", Kind::Flag}};
constexpr Operation kOperations[] = {
    {"listVocoders", {}, true},
    {"listPlugins", {}, true},
    {"setPluginReceivers", kAllowed, true},
};

void replace_all(std::string& text, std::string_view from, std::string_view to)
{
    for (std::size_t at = text.find(from); at != std::string::npos;
         at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

// The engine's sentence with the folder's name where it has its whole path,
// which `directory` gives once.
[[nodiscard]] std::string sentence(std::string text, const std::string& directory)
{
    const std::size_t end = directory.find_last_not_of("\\/");
    if (end != std::string::npos) {
        const std::string whole = directory.substr(0, end + 1);
        const std::size_t cut = whole.find_last_of("\\/");
        const std::string leaf = cut == std::string::npos ? whole : whole.substr(cut + 1);
        replace_all(text, whole, leaf);
    }
    return plain_text(text, kMostSentence);
}

void add_refusal(JsonObject& out, bool loaded, std::string_view refusal)
{
    if (loaded) {
        out.add_null("refusal");
    } else {
        out.add_string("refusal", plain_text(refusal, kMostName));
    }
}

[[nodiscard]] std::string offer_json(const rpc::VocoderOfferInfo& offer)
{
    std::vector<std::string> modes;
    for (std::size_t i = 0; i < std::min(offer.modes.size(), kMostModes); ++i) {
        modes.push_back(plain_text(offer.modes[i], kMostName));
    }
    return JsonObject()
        .add_string("name", plain_text(offer.name, kMostName))
        .add_string("kind", plain_text(offer.kind, kMostName))
        .add_u64("bitCount", offer.bit_count)
        .add_u64("pcmFrames", offer.pcm_frames)
        .add_u64("sampleRate", offer.sample_rate)
        .add_raw("modes", strings(modes))
        .str();
}

class Plugins final : public Part {
public:
    std::string_view name() const override { return "plugins"; }
    std::span<const Operation> operations() const override { return plugins_operations(); }

    Answer<Job> begin(const webgate::Command& command, Bench&) override
    {
        if (command.op == "listVocoders") {
            return Job{.work = [](rpc::Client& client) -> Answer<std::string> {
                const auto found = client.vocoder_plugins();
                return found ? Answer<std::string>(vocoders_json(*found))
                             : std::unexpected(engine_refusal(found.error()));
            }};
        }
        if (command.op == "listPlugins") {
            return Job{.work = [](rpc::Client& client) -> Answer<std::string> {
                const auto found = client.engine_plugins();
                return found ? Answer<std::string>(plugins_json(*found))
                             : std::unexpected(engine_refusal(found.error()));
            }};
        }
        const bool allowed = *command.get_bool("allowed");
        // Auto DV keeps plugins off its channels, so while it is on the choice
        // only waits for it to end.
        const bool send = !(allowed && auto_dv_);
        return Job{
            .work = [allowed, send](rpc::Client& client) -> Answer<std::string> {
                if (send) {
                    if (const auto set = client.set_plugin_receivers(allowed); !set) {
                        return std::unexpected(engine_refusal(set.error()));
                    }
                }
                return plugin_receivers_json(allowed);
            },
            .after = [this, allowed](Answer<std::string> done, Bench& bench) -> Answer<Outcome> {
                if (!done) {
                    // A late engine may still have done it.
                    if (done.error().code == code::kTimeout) {
                        apply(bench);
                    }
                    return std::unexpected(done.error());
                }
                const auto before = std::exchange(choice_, allowed);
                if (const auto kept = bench.keep(kKeptAllowed, *done); !kept) {
                    choice_ = before;
                    apply(bench);
                    return refuse(code::kRefused, kept.error().message);
                }
                if (allowed && auto_dv_) {
                    apply(bench);  // it was turned on in the meantime
                }
                return Outcome{.json = *done};
            }};
    }

    void started(Bench& bench) override
    {
        choice_.reset();
        if (const auto kept = bench.kept(kKeptAllowed)) {
            if (const auto object = as_args(*kept)) {
                if (const auto allowed = object->get_bool("allowed")) {
                    choice_ = *allowed;
                }
            }
        }
        // Without a choice the engine is left as it is, as the desktop does.
        if (choice_) {
            apply(bench);
        }
    }

    void leaving(Bench& bench) override
    {
        if (choice_ == false && bench.client() != nullptr) {
            static_cast<void>(bench.client()->set_plugin_receivers(true));
        }
    }

    void stopped() override { retry_ = false; }

    void reset() override
    {
        choice_.reset();
        auto_dv_ = false;
    }

    void tick(Bench& bench, Clock::time_point now) override
    {
        if (retry_ && now >= next_) {
            next_ = now + kRetry;
            apply(bench);
        }
    }

    // The voice part refuses plugins while Auto DV is on and allows them when it
    // ends, which is not what a client that refused them itself wants.
    void commanded(Bench& bench, const webgate::Command& command, const Outcome& outcome) override
    {
        if (command.op != "autoDv" && command.op != "trunkFollow") {
            return;
        }
        const auto result = as_args(outcome.json);
        if (!result) {
            return;
        }
        const auto on = result->get_bool(command.op == "autoDv" ? "on" : "autoDv");
        if (!on) {
            return;
        }
        if (std::exchange(auto_dv_, *on) && !*on && choice_ == false) {
            apply(bench);
        }
    }

private:
    // Puts the engine to what holds now. A choice never made is "allowed", the
    // engine's own default.
    void apply(Bench& bench)
    {
        rpc::Client* client = bench.client();
        if (client == nullptr) {
            return;
        }
        const auto set = client->set_plugin_receivers(choice_.value_or(true) && !auto_dv_);
        // An engine that refuses is older than the call and always will.
        retry_ = !set && engine_refusal(set.error()).code == code::kTimeout;
    }

    std::optional<bool> choice_;
    bool auto_dv_ = false;
    bool retry_ = false;
    Clock::time_point next_;
};

}  // namespace

std::span<const Operation> plugins_operations() { return kOperations; }

std::unique_ptr<Part> make_plugins() { return std::make_unique<Plugins>(); }

std::string vocoders_json(const rpc::VocoderPlugins& found)
{
    std::vector<std::string> files;
    for (std::size_t i = 0; i < std::min(found.files.size(), kMostFiles); ++i) {
        const rpc::VocoderPluginFile& f = found.files[i];
        std::vector<std::string> offers;
        for (std::size_t j = 0; j < std::min(f.offers.size(), kMostOffers); ++j) {
            offers.push_back(offer_json(f.offers[j]));
        }
        JsonObject out;
        out.add_string("file", plain_text(f.file, kMostName)).add_bool("loaded", f.loaded);
        add_refusal(out, f.loaded, f.refusal);
        files.push_back(out.add_string("detail", sentence(f.detail, found.directory))
                            .add_raw("offers", json_list(offers))
                            .str());
    }
    return JsonObject()
        .add_string("directory", plain_text(found.directory, kMostPath))
        .add_string("status", found.scanned ? sentence(found.status, found.directory)
                                            : "This engine did not look for vocoders.")
        .add_raw("files", json_list(files))
        .str();
}

std::string plugins_json(const rpc::EnginePlugins& found)
{
    std::vector<std::string> files;
    for (std::size_t i = 0; i < std::min(found.files.size(), kMostFiles); ++i) {
        const rpc::EnginePluginFile& f = found.files[i];
        JsonObject out;
        out.add_string("file", plain_text(f.file, kMostName))
            .add_string("name", plain_text(f.name, kMostName))
            .add_string("version", plain_text(f.version, kMostName))
            .add_bool("loaded", f.loaded)
            .add_bool("running", f.running);
        add_refusal(out, f.loaded, f.refusal);
        files.push_back(out.add_string("detail", sentence(f.detail, found.directory)).str());
    }
    return JsonObject()
        .add_string("directory", plain_text(found.directory, kMostPath))
        .add_bool("disabled", found.disabled)
        .add_string("status", found.scanned ? sentence(found.status, found.directory)
                                            : "This engine did not look for plugins.")
        .add_raw("files", json_list(files))
        .str();
}

std::string plugin_receivers_json(bool allowed)
{
    return JsonObject().add_bool("allowed", allowed).str();
}

}  // namespace revenant::gateway
