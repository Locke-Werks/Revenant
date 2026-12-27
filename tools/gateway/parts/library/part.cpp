#include "tools/gateway/parts/library/part.h"

#include <algorithm>
#include <exception>
#include <format>
#include <utility>
#include <vector>

#include "models/capture_saved.h"
#include "models/memories.h"
#include "tools/gateway/arguments.h"
#include "tools/gateway/parts/library/capture.h"
#include "tools/gateway/parts/library/folders.h"
#include "tools/gateway/parts/library/recordings.h"
#include "tools/gateway/settings.h"

namespace revenant::gateway {

namespace {

constexpr std::string_view kKeptFolder = "library:folder";

constexpr double kMostDb = 200.0;
constexpr double kMostWord = 64.0;
constexpr std::size_t kMostTermBytes = 128;

constexpr Argument kList[] = {{"filter", Kind::Label, kOptional, 0, 128}};
constexpr Argument kCatalog[] = {
    {"fromNs", Kind::Decimal, kOptional, 0, kMostUnixNs},
    {"toNs", Kind::Decimal, kOptional, 0, kMostUnixNs},
};
constexpr Argument kSearch[] = {
    {"fromNs", Kind::Decimal, kOptional, 0, kMostUnixNs},
    {"toNs", Kind::Decimal, kOptional, 0, kMostUnixNs},
    {"lowHz", Kind::Whole, kOptional, 0, kHz},
    {"highHz", Kind::Whole, kOptional, 0, kHz},
    {"minConfidence", Kind::Number, kOptional, 0, 1},
    {"minSnrDb", Kind::Number, kOptional, -kMostDb, kMostDb},
    {"minDurationNs", Kind::Decimal, kOptional, 0, kMostUnixNs},
    {"family", Kind::Label, kOptional, 0, kMostWord},
    {"decoder", Kind::Label, kOptional, 0, kMostWord},
    {"decoded", Kind::List, kOptional, 0, 16},
    {"limit", Kind::Whole, kOptional, 1, kMostHits},
};
constexpr Argument kOccupancy[] = {
    {"fromNs", Kind::Decimal, true, 0, kMostUnixNs},
    {"toNs", Kind::Decimal, true, 0, kMostUnixNs},
    {"bucketNs", Kind::Decimal, true, 1, kMostUnixNs},
    {"lowHz", Kind::Whole, true, 0, kHz},
    {"highHz", Kind::Whole, true, 0, kHz},
};
constexpr Argument kSettings[] = {
    {"on", Kind::Flag, kOptional},
    {"folder", Kind::Text, kOptional, 0, 1024},
    {"retainBytes", Kind::Decimal, kOptional, 0, static_cast<double>(kMostRetain)},
    {"maxAgeSeconds", Kind::Whole, kOptional, 0, static_cast<double>(kMostAge)},
};

[[nodiscard]] std::optional<std::int64_t> hertz(const Command& c, std::string_view key)
{
    const auto value = given(c, key) ? c.get_double(key) : fail("absent");
    return value ? std::optional(static_cast<std::int64_t>(*value)) : std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_range(const Command& c)
{
    const auto from = decimal_arg(c, "fromNs");
    const auto to = decimal_arg(c, "toNs");
    if (from && to && *from >= *to) {
        return bad("fromNs must be before toNs.");
    }
    const auto low = hertz(c, "lowHz");
    const auto high = hertz(c, "highHz");
    if (low && high && *low >= *high) {
        return bad("lowHz must be below highHz.");
    }
    return std::nullopt;
}

using Terms = std::vector<std::pair<std::string, std::string>>;

// Nothing when one is no {key, value} of a sensible length.
[[nodiscard]] std::optional<Terms> terms_of(const Command& c)
{
    Terms out;
    if (!given(c, "decoded")) {
        return out;
    }
    const auto items = objects_arg(c, "decoded");
    if (!items) {
        return std::nullopt;
    }
    for (const Command& item : *items) {
        auto key = item.get_string("key");
        auto value = item.get_string("value");
        if (!key || !value || key->empty() || value->empty() || key->size() > kMostTermBytes ||
            value->size() > kMostTermBytes) {
            return std::nullopt;
        }
        out.emplace_back(std::move(*key), std::move(*value));
    }
    return out;
}

[[nodiscard]] std::optional<Refusal> check_search(const Command& c)
{
    if (!terms_of(c)) {
        return bad(std::format("decoded must be a list of a key and a value, each a text of 1 to {} "
                               "bytes.",
                               kMostTermBytes));
    }
    return check_range(c);
}

[[nodiscard]] std::optional<Refusal> check_occupancy(const Command& c)
{
    if (auto wrong = check_range(c)) {
        return wrong;
    }
    const std::int64_t span = *decimal_arg(c, "toNs") - *decimal_arg(c, "fromNs");
    if ((span - 1) / *decimal_arg(c, "bucketNs") >= kMostBuckets) {
        return bad(std::format("That is more than {} buckets.", kMostBuckets));
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Refusal> check_settings(const Command& c)
{
    const auto retain = decimal_arg(c, "retainBytes");
    if (retain && *retain != 0 && *retain < kLeastRetain) {
        return bad(std::format("retainBytes must be 0 for no limit, or at least {}.", kLeastRetain));
    }
    const auto age = given(c, "maxAgeSeconds") ? c.get_double("maxAgeSeconds").value_or(0.0) : 0.0;
    if (age != 0.0 && age < static_cast<double>(kLeastAge)) {
        return bad(std::format("maxAgeSeconds must be 0 for no limit, or at least {}.", kLeastAge));
    }
    return std::nullopt;
}

constexpr Operation kOps[] = {
    {"listRecordings", kList, true},
    {"captureCatalog", kCatalog, true, check_range},
    {"captureSearch", kSearch, true, check_search},
    {"captureOccupancy", kOccupancy, true, check_occupancy},
    {"captureSettings", kSettings, false, check_settings},
};

[[nodiscard]] rpc::CaptureQuery query_of(const Command& c)
{
    const auto text = [&](std::string_view key) {
        return given(c, key) ? c.get_string(key).value_or(std::string()) : std::string();
    };
    rpc::CaptureQuery out;
    out.from_ns = decimal_arg(c, "fromNs");
    out.to_ns = decimal_arg(c, "toNs");
    out.freq_low_hz = hertz(c, "lowHz");
    out.freq_high_hz = hertz(c, "highHz");
    if (given(c, "minConfidence")) {
        out.min_confidence = c.get_double("minConfidence").value_or(0.0);
    }
    if (given(c, "minSnrDb")) {
        out.min_snr_db = c.get_double("minSnrDb").value_or(0.0);
    }
    out.min_duration_ns = decimal_arg(c, "minDurationNs").value_or(0);
    out.family = text("family");
    out.decoder = text("decoder");
    out.decoded = terms_of(c).value_or(Terms{});
    return out;
}

class Library final : public Part {
public:
    explicit Library(LibraryConfig config) : config_(std::move(config)) {}

    std::string_view name() const override { return "library"; }
    std::span<const Operation> operations() const override { return library_operations(); }

    Answer<Job> begin(const Command& c, Bench& bench) override
    {
        if (c.op == "listRecordings") {
            return Job{.work = [recent = recent(bench),
                                filter = given(c, "filter")
                                             ? c.get_string("filter").value_or(std::string())
                                             : std::string()](rpc::Client&) -> Answer<std::string> {
                           try {
                               return recordings_json(list_recordings(recent, filter));
                           } catch (const std::exception&) {
                               return refuse(code::kRefused, "The recordings could not be read.");
                           }
                       },
                       .after = {}};
        }
        if (c.op == "captureCatalog") {
            return Job{.work = [from = decimal_arg(c, "fromNs"),
                                to = decimal_arg(c, "toNs")](rpc::Client& engine)
                           -> Answer<std::string> {
                           const auto catalog = engine.capture_catalog(from, to);
                           if (!catalog) {
                               return std::unexpected(engine_refusal(catalog.error()));
                           }
                           return catalog_json(*catalog);
                       },
                       .after = {}};
        }
        if (c.op == "captureSearch") {
            const auto limit = given(c, "limit") ? c.get_u64("limit").value_or(kMostHits)
                                                 : std::uint64_t{kMostHits};
            // Where the engine captures is told nowhere but in a hit.
            const auto root = std::make_shared<std::string>();
            // Without a limit to the engine, which would give the oldest.
            return Job{
                .work = [query = query_of(c), limit = static_cast<std::uint32_t>(limit),
                         root](rpc::Client& engine) -> Answer<std::string> {
                    const auto found = engine.capture_search(query);
                    if (!found) {
                        return std::unexpected(engine_refusal(found.error()));
                    }
                    if (!found->hits.empty()) {
                        *root = replay_root(found->hits.front().replay_uri).value_or(std::string());
                    }
                    return search_json(*found, limit);
                },
                .after = [this, root](Answer<std::string> done, Bench&) -> Answer<Outcome> {
                    if (!done) {
                        return std::unexpected(done.error());
                    }
                    if (!root->empty()) {
                        root_ = *root;
                    }
                    return Outcome{.json = std::move(*done)};
                }};
        }
        if (c.op == "captureOccupancy") {
            rpc::CaptureOccupancyRequest request;
            request.from_ns = decimal_arg(c, "fromNs").value_or(0);
            request.to_ns = decimal_arg(c, "toNs").value_or(0);
            request.bucket_ns = decimal_arg(c, "bucketNs").value_or(0);
            request.freq_low_hz = hertz(c, "lowHz").value_or(0);
            request.freq_high_hz = hertz(c, "highHz").value_or(0);
            return Job{.work = [request](rpc::Client& engine) -> Answer<std::string> {
                           const auto buckets = engine.capture_occupancy(request);
                           if (!buckets) {
                               return std::unexpected(engine_refusal(buckets.error()));
                           }
                           return occupancy_json(*buckets);
                       },
                       .after = {}};
        }
        return refuse(code::kUnknownOp, "This gateway does not know that command.");
    }

    Answer<Outcome> run(const Command& c, Bench& bench) override
    {
        if (c.op != "captureSettings") {
            return refuse(code::kUnknownOp, "This gateway does not know that command.");
        }
        launch::CaptureChoice now = saved_capture(reader(bench), config_.default_capture_folder);
        launch::CaptureChoice next = now;
        if (given(c, "on")) {
            next.enabled = c.get_bool("on").value_or(next.enabled);
        }
        if (const auto bytes = decimal_arg(c, "retainBytes")) {
            next.retain = retain_text(*bytes);
        }
        if (given(c, "maxAgeSeconds")) {
            next.max_age = age_text(
                static_cast<std::int64_t>(c.get_double("maxAgeSeconds").value_or(0.0)));
        }
        if (given(c, "folder")) {
            const auto folder = allowed_folder(c.get_string("folder").value_or(std::string()),
                                               now, bench);
            if (!folder) {
                return refuse(code::kRefused,
                              "Only the desktop's capture folder, or a folder inside it, can be "
                              "chosen from here.");
            }
            next.folder = std::move(*folder);
        }
        const bool same = next.enabled == now.enabled && next.folder == now.folder &&
                          next.retain == now.retain && next.max_age == now.max_age;
        if (!same) {
            if (auto wrong = store(now, next, bench)) {
                return std::unexpected(std::move(*wrong));
            }
            if (!before_) {
                before_ = std::move(now);
            }
        }
        const auto running = config_.running ? config_.running() : std::nullopt;
        const auto& started_with = running ? running : before_;
        return Outcome{.json = capture_settings_json(
                           next, started_with && captures_differ(*started_with, next))};
    }

    std::optional<Answer<std::string>> source_address(Bench& bench, const std::string& uri,
                                                      const StatedValues& stated) override
    {
        const std::string scheme = ui::fold_case(uri.substr(0, uri.find(':')));
        if (scheme != "file" && scheme != "capture") {
            return std::nullopt;
        }
        if (stated.any() && scheme == "capture") {
            return refuse(code::kRefused,
                          "centerHz, sampleRate and format are for a recording only.");
        }
        try {
            if (stated.any()) {
                if (auto address = completed_address(recent(bench), uri, stated)) {
                    return address;
                }
            } else if (scheme == "file" ? lists_recording(recent(bench), uri) : replays(uri, bench)) {
                return uri;
            }
        } catch (const std::exception&) {
            // As one that is not on the list.
        }
        return refuse(code::kRefused,
                      scheme == "file" ? "Only a recording from the list can be opened from here."
                                       : "Only what the engine captured can be replayed from here.");
    }

    void leaving(Bench&) override { engine_stays_ = true; }
    void stopped() override
    {
        if (!std::exchange(engine_stays_, false)) {
            root_.clear();
            before_.reset();
        }
    }

private:
    [[nodiscard]] const webgate::DesktopValueReader& reader(const Bench& bench) const
    {
        return config_.read ? config_.read : bench.desktop().settings;
    }

    [[nodiscard]] std::vector<ui::RecentRecording> recent(const Bench& bench) const
    {
        const auto& read = reader(bench);
        return recent_from(read ? read("recordings", "recent").value_or(std::string())
                                : std::string());
    }

    // The folder in force, the desktop's own default, and the one it had before
    // a client chose another, so that the client can go back.
    [[nodiscard]] std::vector<std::string> capture_folders(const launch::CaptureChoice& now,
                                                           const Bench& bench) const
    {
        std::vector<std::string> out{folder_text(now), config_.default_capture_folder};
        if (const auto kept = bench.kept(kKeptFolder)) {
            if (const auto object = as_args(R"({"folder":)" + *kept + "}")) {
                out.push_back(object->get_string("folder").value_or(std::string()));
            }
        }
        std::erase(out, std::string());
        return out;
    }

    [[nodiscard]] std::optional<std::wstring> allowed_folder(const std::string& asked,
                                                             const launch::CaptureChoice& now,
                                                             const Bench& bench) const
    {
        for (const std::string& root : capture_folders(now, bench)) {
            const auto inside = path_below(root, asked);
            const auto path = inside ? path_from(*inside) : std::nullopt;
            if (path) {
                return std::filesystem::path(*path).make_preferred().wstring();
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Refusal> store(const launch::CaptureChoice& now,
                                               const launch::CaptureChoice& next, Bench& bench)
    {
        const launch::CaptureProblems problems = launch::capture_problems(next);
        for (const std::string& problem : {problems.folder, problems.retain, problems.max_age}) {
            if (!problem.empty()) {
                return Refusal{code::kRefused, "The capture cannot be set like this: " + problem + "."};
            }
        }
        if (!config_.write) {
            return Refusal{code::kRefused, "This gateway cannot change the desktop's settings."};
        }
        if (now.folder != next.folder) {
            // One inside the folder that is kept, or the default, is reached
            // without being kept itself.
            const std::string old = folder_text(now);
            const auto roots = capture_folders({}, bench);
            if (!old.empty() && std::ranges::none_of(roots, [&](const std::string& root) {
                    return path_below(root, old).has_value();
                })) {
                if (const auto kept = bench.keep(kKeptFolder, json_string(old)); !kept) {
                    return Refusal{code::kRefused, kept.error().message};
                }
            }
        }

        struct Change {
            std::string_view name;
            std::string from;
            std::string to;
        };
        const auto flag = [](bool on) { return std::string(on ? "true" : "false"); };
        const auto folder = [](const launch::CaptureChoice& c) {
            std::string out = folder_text(c);
            std::ranges::replace(out, '/', '\\');
            return out;
        };
        // The switch last, so that it never turns a capture on without its limits.
        const Change changes[] = {
            {ui::kCaptureFolderLeaf, folder(now), folder(next)},
            {ui::kCaptureRetainLeaf, now.retain, next.retain},
            {ui::kCaptureMaxAgeLeaf, now.max_age, next.max_age},
            {ui::kCaptureEnabledLeaf, flag(now.enabled), flag(next.enabled)},
        };
        std::vector<const Change*> done;
        for (const Change& change : changes) {
            if (change.from == change.to) {
                continue;
            }
            if (const auto wrote = config_.write(change.name, change.to); !wrote) {
                for (const Change* back : done) {
                    static_cast<void>(config_.write(back->name, back->from));
                }
                return Refusal{code::kRefused, wrote.error().message};
            }
            done.push_back(&change);
        }
        return std::nullopt;
    }

    [[nodiscard]] bool replays(const std::string& uri, const Bench& bench) const
    {
        const auto root = replay_root(uri);
        if (!root) {
            return false;
        }
        if (*root == root_) {
            return true;
        }
        const auto now = saved_capture(reader(bench), config_.default_capture_folder);
        return std::ranges::any_of(capture_folders(now, bench), [&](const std::string& folder) {
            return names_folder(*root, folder);
        });
    }

    LibraryConfig config_;
    // As the engine's own replay addresses name its capture.
    std::string root_;
    // What was saved before the first change, while the engine from then runs.
    std::optional<launch::CaptureChoice> before_;
    bool engine_stays_ = false;
};

}  // namespace

EngineCapture::EngineCapture(const LibraryConfig& desktop, webgate::DesktopValueReader settings)
    : read_(desktop.read),
      settings_(std::move(settings)),
      default_folder_(desktop.default_capture_folder)
{
}

void EngineCapture::choose_high_rate_audio(std::optional<bool> own)
{
    const std::lock_guard lock(mutex_);
    own_high_rate_ = own;
}

launch::CaptureChoice EngineCapture::next()
{
    launch::CaptureChoice choice = saved_capture(read_, default_folder_);
    const bool desktop_high_rate = desktop_high_rate_audio(settings_);
    const std::lock_guard lock(mutex_);
    choice.audio_rate = own_high_rate_.value_or(desktop_high_rate) ? kHighAudioRate : 0;
    running_ = choice;
    return choice;
}

std::optional<launch::CaptureChoice> EngineCapture::running() const
{
    const std::lock_guard lock(mutex_);
    return running_;
}

std::span<const Operation> library_operations() { return kOps; }

std::unique_ptr<Part> make_library(LibraryConfig config)
{
    return std::make_unique<Library>(std::move(config));
}

}  // namespace revenant::gateway
