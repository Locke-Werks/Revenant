#include "tools/gateway/parts/bursts/part.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <optional>
#include <string_view>
#include <tuple>
#include <utility>

#include "models/burst_feed.h"
#include "tools/gateway/commands.h"
#include "tools/gateway/plain_text.h"

namespace revenant::gateway {

namespace {

using namespace std::chrono_literals;

constexpr Operation kOperations[] = {{"clearBursts"}};

// The desktop's tick: bursts close within one of their hang time.
constexpr auto kStep = 500ms;
// Text and names wait for this long after the last event. A start or an end
// does not.
constexpr auto kChanges = 1000ms;

// More than a client is given, so that a station on the air for hours is not
// dropped, and taken for a new burst, once 500 others have come and gone. Far
// fewer than the desktop keeps, because the walks over them are on the lane.
constexpr std::size_t kKept = 2'000;

constexpr std::size_t kMostText = 1'000;    // bytes of `text` and `transcript` each
constexpr std::size_t kMostHeard = 16;
constexpr std::size_t kMostHeardValue = 100;
constexpr std::size_t kMostMode = 64;
// Of all rows together, well inside what may wait for a slow client.
constexpr std::size_t kMostBytes = 1024 * 1024;

[[nodiscard]] ui::BurstConfig timeline_config()
{
    ui::BurstConfig config;
    config.max_bursts = kKept;
    return config;
}

// The fields whose change is an event. The rest of a row moves with every
// detection of a signal on the air, and goes along when one of these does.
[[nodiscard]] JsonObject telling_fields(const ui::Burst& b)
{
    JsonObject o;
    o.add_raw("id", decimal_unsigned(b.id))
        .add_string("mode", plain_text(b.mode, kMostMode))
        .add_raw("startNs", decimal(b.start_ns))
        .add_bool("onAir", b.open);
    if (!b.open) {
        o.add_raw("endNs", decimal(b.end_ns));
    }
    if (const std::string text = b.decoded(); !text.empty()) {
        o.add_string("text", plain_text(text, kMostText));
    }
    if (const std::string said = b.transcript(); !said.empty()) {
        o.add_string("transcript", plain_text(said, kMostText));
    }
    std::vector<std::string> heard;
    for (const std::string& id : b.ids()) {
        if (heard.size() == kMostHeard) {
            break;
        }
        const auto at = id.find('=');
        if (at == std::string::npos) {
            continue;
        }
        heard.push_back(JsonObject()
                            .add_string("key", plain_text(std::string_view(id).substr(0, at), kMostMode))
                            .add_string("value", plain_text(std::string_view(id).substr(at + 1),
                                                            kMostHeardValue))
                            .str());
    }
    if (!heard.empty()) {
        o.add_raw("heard", json_list(heard));
    }
    return o;
}

[[nodiscard]] std::string row_json(JsonObject telling, const ui::Burst& b)
{
    return telling.add_i64("hz", b.center_hz)
        .add_i64("bandwidthHz", b.bandwidth_hz)
        .add_raw("snrDb", level(b.peak_snr_db))
        .str();
}

// The message as it will be kept, when its text is longer than a client is
// ever shown of a whole burst.
template <class Message, class Use>
void with_short_text(const Message& message, Use&& use)
{
    if (message.text.size() <= kMostText) {
        use(message);
        return;
    }
    Message copy = message;
    copy.text = plain_text(message.text, kMostText);
    use(copy);
}

class Bursts final : public Part {
public:
    explicit Bursts(BurstsConfig config) : config_(std::move(config)), feed_(timeline_config())
    {
        if (!config_.now_ns) {
            config_.now_ns = [] {
                return std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                    .count();
            };
        }
    }

    std::string_view name() const override { return "bursts"; }
    std::span<const Operation> operations() const override { return bursts_operations(); }

    Answer<Outcome> run(const webgate::Command&, Bench& bench) override
    {
        feed_.clear();
        tell_whole(bench);
        return Outcome{};
    }

    void started(Bench& bench) override
    {
        new_detector();
        tell_whole(bench);
    }

    void reset() override
    {
        feed_ = ui::BurstFeed(timeline_config());
        told_.clear();
        due_ = {};
        next_change_ = {};
        fed_ = false;
    }

    void source_changed(Bench&) override
    {
        new_detector();
        fed_ = true;
    }

    bool wants_detections() const override { return true; }

    void detections(Bench& bench, const rpc::DetectionList& list, std::uint64_t now_index) override
    {
        // 0 is a source whose position could not be read this time.
        feed_.anchor(now_index != 0 ? now_index : list.last_decision,
                     static_cast<double>(bench.radio().rate_hz), config_.now_ns());
        feed_.detections(list.detections);
        fed_ = true;
    }

    void transcript(Bench&, std::uint32_t, const rpc::Transcript& transcript) override
    {
        with_short_text(transcript, [this](const rpc::Transcript& t) {
            feed_.transcript(t, config_.now_ns());
        });
    }

    void decoded(Bench& bench, std::uint32_t vrx, const rpc::DecodedMessage& message,
                 std::int64_t arrived_unix_ns) override
    {
        // One on the whole band has no frequency to find a burst by.
        if (vrx == 0) {
            return;
        }
        const auto placed = bench.receiver(vrx);
        const std::int64_t hz = placed ? placed->receiver->hz : 0;
        with_short_text(message, [&](const rpc::DecodedMessage& m) {
            feed_.decoded(m, hz, arrived_unix_ns, config_.now_ns());
        });
    }

    void tick(Bench& bench, Clock::time_point at) override
    {
        if (!fed_ && at < due_) {
            return;
        }
        fed_ = false;
        due_ = at + kStep;
        const std::int64_t now = config_.now_ns();
        for (const Bench::Placed& placed : bench.all()) {
            const Receiver& r = *placed.receiver;
            // What the desktop's rack adopts: a plugin's and another session's.
            if (r.opened_by == "client" || r.opened_by == "engine" || r.hz <= 0) {
                continue;
            }
            feed_.receiver({.key = r.vrx,
                            .hz = r.hz,
                            .bandwidth_hz = r.placement.granted_high - r.placement.granted_low,
                            .mode = std::string(mode_name(r.params.demod))},
                           now - std::chrono::nanoseconds(kStep).count(), now);
        }
        feed_.tick(now);
        report(bench, at);
    }

private:
    struct Row {
        std::uint64_t id = 0;
        bool on_air = false;
        std::string telling;
        std::string json;
    };
    struct Told {
        bool on_air = false;
        std::string telling;
    };

    // The next detections are a new detector's: its track ids and its samples
    // are counted anew, so a burst left open would take up a stranger's.
    void new_detector()
    {
        feed_.close_open();
        feed_.forget_tracks();
    }

    // What the client is to have: those on the air, then those that ended last,
    // and all of them in one order, newest first. By their start, a long one
    // would be gone at its end, before the client is told of the end.
    [[nodiscard]] std::vector<Row> rows() const
    {
        std::vector<const ui::Burst*> shown;
        for (const ui::Burst& b : feed_.timeline().bursts()) {
            shown.push_back(&b);
        }
        std::ranges::sort(shown, std::ranges::greater{}, [](const ui::Burst* b) {
            return std::tuple(b->open, b->open ? b->start_ns : b->end_ns, b->id);
        });
        if (shown.size() > config_.most) {
            shown.resize(config_.most);
        }
        std::vector<std::pair<const ui::Burst*, Row>> made;
        std::size_t bytes = 0;
        for (const ui::Burst* b : shown) {
            const JsonObject telling = telling_fields(*b);
            Row row{b->id, b->open, telling.str(), row_json(telling, *b)};
            bytes += row.json.size() + 1;
            if (bytes > kMostBytes) {
                break;
            }
            made.emplace_back(b, std::move(row));
        }
        std::ranges::sort(made, std::ranges::greater{}, [](const auto& entry) {
            return std::pair(entry.first->start_ns, entry.first->id);
        });
        std::vector<Row> out;
        out.reserve(made.size());
        for (auto& [burst, row] : made) {
            out.push_back(std::move(row));
        }
        return out;
    }

    [[nodiscard]] static std::string whole(const std::vector<Row>& rows)
    {
        std::vector<std::string> items;
        items.reserve(rows.size());
        for (const Row& row : rows) {
            items.push_back(row.json);
        }
        return bursts_event(items);
    }

    void remember(const std::vector<Row>& rows)
    {
        told_.clear();
        for (const Row& row : rows) {
            told_[row.id] = {row.on_air, row.telling};
        }
    }

    void tell_whole(Bench& bench)
    {
        const std::vector<Row> now = rows();
        bench.tell(name(), whole(now));
        remember(now);
    }

    void report(Bench& bench, Clock::time_point at)
    {
        const std::vector<Row> now = rows();
        std::vector<std::string> changed;
        bool prompt = false;
        std::size_t stayed = 0;
        for (const Row& row : now) {
            const auto before = told_.find(row.id);
            stayed += before != told_.end() ? 1 : 0;
            if (before != told_.end() && before->second.telling == row.telling) {
                continue;
            }
            changed.push_back(row.json);
            prompt = prompt || before == told_.end() || before->second.on_air != row.on_air;
        }
        std::vector<std::uint64_t> removed;
        if (stayed != told_.size()) {
            std::vector<std::uint64_t> ids;
            for (const Row& row : now) {
                ids.push_back(row.id);
            }
            std::ranges::sort(ids);
            for (const auto& [id, told] : told_) {
                if (!std::ranges::binary_search(ids, id)) {
                    removed.push_back(id);
                }
            }
        }
        if ((changed.empty() && removed.empty()) || (!prompt && at < next_change_)) {
            return;
        }
        next_change_ = at + kChanges;
        bench.tell(name(), whole(now), bursts_change_event(changed, removed, now.size()));
        remember(now);
    }

    BurstsConfig config_;
    ui::BurstFeed feed_;
    // The rows as the client has them, by id.
    std::map<std::uint64_t, Told> told_;
    Clock::time_point due_{};
    Clock::time_point next_change_{};
    bool fed_ = false;
};

}  // namespace

std::span<const Operation> bursts_operations() { return kOperations; }

std::unique_ptr<Part> make_bursts(BurstsConfig config)
{
    return std::make_unique<Bursts>(std::move(config));
}

std::string burst_json(const ui::Burst& burst) { return row_json(telling_fields(burst), burst); }

std::string bursts_event(const std::vector<std::string>& items)
{
    return event("bursts", JsonObject()
                               .add_bool("whole", true)
                               .add_raw("items", json_list(items))
                               .add_u64("total", items.size()));
}

std::string bursts_change_event(const std::vector<std::string>& items,
                                const std::vector<std::uint64_t>& removed, std::size_t total)
{
    JsonObject o;
    o.add_bool("whole", false).add_raw("items", json_list(items));
    if (!removed.empty()) {
        std::vector<std::string> ids;
        for (const std::uint64_t id : removed) {
            ids.push_back(decimal_unsigned(id));
        }
        o.add_raw("removed", json_list(ids));
    }
    return event("bursts", o.add_u64("total", total));
}

}  // namespace revenant::gateway
