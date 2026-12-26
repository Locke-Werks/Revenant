#include "tools/gateway/parts/images/part.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <string_view>
#include <utility>

#include "models/decoded_images.h"

namespace revenant::gateway {

namespace {

using ui::DecodedImage;
using ui::DecodedImageState;
using EventKind = rpc::DecodedImageEvent::Kind;

constexpr std::size_t kMostNameBytes = 64;

constexpr Argument kGetImage[] = {{"image", Kind::Whole, true, 1.0, kId}};
constexpr Operation kOperations[] = {
    {"listImages"},
    {"getImage", kGetImage},
    {"clearImages"},
};

[[nodiscard]] std::string_view colour_name(rpc::ImageColour colour)
{
    return colour == rpc::ImageColour::Rgb888 ? "rgb" : "grey";
}

void add_origin(JsonObject& out, const ImageItem& item)
{
    if (item.vrx != 0) {
        out.add_u64("vrx", item.vrx);
    }
    out.add_string("decoder", item.decoder).add_string("mode", item.mode);
    out.add_u64("width", item.width);
}

[[nodiscard]] ImageItem item_of(const DecodedImage& image)
{
    ImageItem item;
    item.image = static_cast<std::uint32_t>(image.image_id);
    item.vrx = static_cast<std::uint32_t>(image.vrx);
    item.decoder = image.decoder;
    item.mode = image.mode;
    item.width = image.width;
    item.height = image.height();
    item.colour = image.colour;
    item.at_ms = image.arrived_ms;
    if (image.state != DecodedImageState::Receiving) {
        item.complete = image.state == DecodedImageState::Complete;
    }
    return item;
}

[[nodiscard]] std::int64_t unix_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

class Images final : public Part {
public:
    std::string_view name() const override { return "images"; }
    std::span<const Operation> operations() const override { return images_operations(); }

    Answer<Outcome> run(const webgate::Command& c, Bench& bench) override
    {
        if (c.op == "listImages") {
            std::vector<ImageItem> items;
            for (const DecodedImage& image : store_.images()) {
                items.push_back(item_of(image));
            }
            return Outcome{.json = images_json(items)};
        }
        if (c.op == "getImage") {
            return get(static_cast<std::uint32_t>(c.get_u64("image").value_or(0)));
        }
        if (c.op == "clearImages") {
            while (store_.size() != 0) {
                evict_oldest(bench);
            }
            return Outcome{};
        }
        return Part::run(c, bench);
    }

    void started(Bench& bench) override
    {
        for (const std::uint32_t number : std::exchange(unsaid_, {})) {
            say_closed(bench, number);
        }
    }

    // Nobody can be told until the engine is back.
    void stopped() override
    {
        for (const auto& [from, live] : std::exchange(live_, {})) {
            mark_closed(live.number, false);
            unsaid_.push_back(live.number);
        }
    }

    // The numbers go on, so that none ever means two pictures.
    void reset() override
    {
        store_.clear();
        live_.clear();
        unsent_.clear();
        unsaid_.clear();
        sending_.reset();
    }

    void tick(Bench& bench, Clock::time_point) override
    {
        close_orphans(bench);
        while (!unsent_.empty()) {
            flush(bench, unsent_.begin()->first);
        }
        send_asked(bench);
    }

    void receivers_changed(Bench& bench) override { close_orphans(bench); }

    void receiver_gone(Bench& bench, std::uint32_t vrx, std::string_view) override
    {
        close_where(bench, [vrx](const From& from, const Live&) { return from.vrx == vrx; });
    }

    void decoder_ended(Bench& bench, std::uint32_t vrx, const std::string& decoder,
                       const std::string&) override
    {
        close_decoder(bench, vrx, decoder);
    }

    // A decoder that is turned off ends without a word.
    void commanded(Bench& bench, const webgate::Command& c, const Outcome&) override
    {
        if (c.op == "setDecoders") {
            const auto vrx = c.get_u64("vrx");
            const auto names = texts_arg(c, "names");
            if (vrx && names) {
                close_where(bench, [&](const From& from, const Live&) {
                    return from.vrx == *vrx && !std::ranges::contains(*names, from.decoder);
                });
            }
        } else if (c.op == "widebandDecode") {
            const auto decoder = c.get_string("decoder");
            if (decoder && !c.get_bool("on").value_or(true)) {
                close_decoder(bench, 0, *decoder);
            }
        }
    }

    void decoded_image(Bench& bench, std::uint32_t vrx, const rpc::DecodedImageEvent& event) override
    {
        close_orphans(bench);
        const From from{vrx, event.vrx, event.decoder, event.image_id};
        if (event.kind == EventKind::Open) {
            open(bench, from, event);
            return;
        }
        // One whose open was lost, or that has been cleared or evicted.
        const auto live = live_.find(from);
        if (live == live_.end()) {
            return;
        }
        if (event.kind == EventKind::Row) {
            row(bench, live->second.number, event);
        } else {
            close(bench, live, event.complete);
        }
    }

private:
    // What the engine calls a picture.
    struct From {
        std::uint32_t vrx = 0;
        std::uint64_t source = 0;  // the engine's receiver, or its tap
        std::string decoder;
        std::uint64_t id = 0;
        friend auto operator<=>(const From&, const From&) = default;
    };
    struct Live {
        std::uint32_t number = 0;
        std::uint64_t engine = 0;  // the receiver's number when it opened
    };
    using LiveImages = std::map<From, Live>;

    // Rows of getImage that have not been handed over.
    struct Sending {
        std::uint32_t number = 0;
        std::uint32_t next = 0;
        bool begun = false;
    };

    [[nodiscard]] bool is_sending(std::uint32_t number) const
    {
        return sending_ && sending_->number == number;
    }

    [[nodiscard]] const DecodedImage* find(std::uint32_t number) const
    {
        const auto& images = store_.images();
        const auto it = std::ranges::find(images, std::uint64_t{number}, &DecodedImage::image_id);
        return it == images.end() ? nullptr : &*it;
    }

    [[nodiscard]] static std::uint32_t rows_per_frame(const DecodedImage& image)
    {
        return static_cast<std::uint32_t>(
            std::clamp<std::size_t>(kImageFrameBytes / image.row_bytes(), 1, 65'535));
    }

    Answer<Outcome> get(std::uint32_t number)
    {
        const DecodedImage* image = find(number);
        if (image == nullptr) {
            return refuse(code::kGone, "That picture is no longer kept.");
        }
        // A client that asks again and again must not be able to pile rows up.
        if (sending_) {
            return refuse(code::kBusy, "The last picture is still being sent.");
        }
        // From the next tick, so that the reply goes first.
        sending_ = Sending{number};
        return Outcome{.json = image_json(number)};
    }

    void open(Bench& bench, const From& from, const rpc::DecodedImageEvent& event)
    {
        // The decoder was made anew and counts from 1 again.
        if (const auto before = live_.find(from); before != live_.end()) {
            close(bench, before, false);
        }
        if (event.width == 0 || event.width > kMostImageWidth) {
            return;
        }
        std::uint64_t engine = 0;
        if (from.vrx != 0) {
            const auto placed = bench.receiver(from.vrx);
            if (!placed) {
                return;
            }
            engine = placed->engine;
        }
        while (store_.size() >= ui::kDecodedImageCapacity) {
            evict_oldest(bench);
        }
        const std::uint32_t number = ++last_number_;
        rpc::DecodedImageEvent own = event;
        own.vrx = from.vrx;
        own.image_id = number;
        own.decoder.resize(std::min(own.decoder.size(), kMostNameBytes));
        own.mode.resize(std::min(own.mode.size(), kMostNameBytes));
        static_cast<void>(store_.apply(own, unix_ms()));
        live_[from] = Live{number, engine};
        bench.say(image_event(item_of(*find(number))));
    }

    void row(Bench& bench, std::uint32_t number, const rpc::DecodedImageEvent& event)
    {
        const DecodedImage& image = *find(number);
        const std::size_t bytes = image.row_bytes();
        const std::size_t needed = (std::size_t{event.row} + 1) * bytes;
        if (event.pixels.size() != bytes || needed > kMostImageBytes) {
            return;
        }
        const std::size_t growth = needed - std::min(needed, image.pixels.size());
        while (growth != 0 && stored_bytes() + growth > kMostImagesBytes) {
            const bool itself = store_.at(0).image_id == number;
            evict_oldest(bench);
            if (itself) {
                return;
            }
        }
        const DecodedImage& kept = *find(number);
        rpc::DecodedImageEvent own = event;
        own.vrx = kept.vrx;
        own.decoder = kept.decoder;
        own.image_id = number;
        static_cast<void>(store_.apply(own, 0));
        unsent_[number].insert(event.row);
    }

    [[nodiscard]] std::size_t stored_bytes() const
    {
        std::size_t sum = 0;
        for (const DecodedImage& image : store_.images()) {
            sum += image.pixels.size();
        }
        return sum;
    }

    void evict_oldest(Bench& bench)
    {
        const auto number = static_cast<std::uint32_t>(store_.at(0).image_id);
        close_where(bench,
                    [number](const From&, const Live& live) { return live.number == number; });
        unsent_.erase(number);
        if (is_sending(number)) {
            break_off(bench);
        }
        store_.drop_front();
    }

    // ---- The end of a picture

    void mark_closed(std::uint32_t number, bool complete)
    {
        const DecodedImage& image = *find(number);
        rpc::DecodedImageEvent end;
        end.kind = EventKind::Close;
        end.vrx = image.vrx;
        end.decoder = image.decoder;
        end.image_id = number;
        end.complete = complete;
        static_cast<void>(store_.apply(end, 0));
    }

    void say_closed(Bench& bench, std::uint32_t number)
    {
        flush(bench, number);
        const DecodedImage& image = *find(number);
        bench.say(image_event(item_of(image)));
        // While it is being sent again, the end of that is the end of both.
        if (!is_sending(number)) {
            bench.image(end_of(image, image.height()));
        }
    }

    LiveImages::iterator close(Bench& bench, LiveImages::iterator live, bool complete)
    {
        const std::uint32_t number = live->second.number;
        const auto next = live_.erase(live);
        mark_closed(number, complete);
        say_closed(bench, number);
        return next;
    }

    template <class Which>
    void close_where(Bench& bench, Which which)
    {
        for (auto it = live_.begin(); it != live_.end();) {
            it = which(it->first, it->second) ? close(bench, it, false) : std::next(it);
        }
    }

    void close_decoder(Bench& bench, std::uint32_t vrx, const std::string& decoder)
    {
        close_where(bench, [&](const From& from, const Live&) {
            return from.vrx == vrx && from.decoder == decoder;
        });
    }

    // Another engine receiver under the same vrx has a decoder of its own, and
    // the one before it will never say that its picture ended.
    void close_orphans(Bench& bench)
    {
        close_where(bench, [&bench](const From& from, const Live& live) {
            if (from.vrx == 0) {
                return false;
            }
            const auto placed = bench.receiver(from.vrx);
            return !placed || placed->engine != live.engine;
        });
    }

    // ---- Rows on their way out

    // `rows` is how many the client can have.
    [[nodiscard]] static ImageRows end_of(const DecodedImage& image, std::uint32_t rows)
    {
        ImageRows out;
        out.image = static_cast<std::uint32_t>(image.image_id);
        out.first_row = rows;
        out.width = image.width;
        out.colour = image.colour == rpc::ImageColour::Rgb888 ? 1 : 0;
        return out;
    }

    [[nodiscard]] static ImageRows rows_of(const DecodedImage& image, std::uint32_t first,
                                           std::uint32_t count)
    {
        ImageRows out = end_of(image, first);
        out.rows = static_cast<std::uint16_t>(count);
        const std::size_t bytes = image.row_bytes();
        const auto begin = image.pixels.begin() + static_cast<std::ptrdiff_t>(first * bytes);
        out.px.assign(begin, begin + static_cast<std::ptrdiff_t>(count * bytes));
        return out;
    }

    // The new rows of a picture, neighbours in one frame.
    void flush(Bench& bench, std::uint32_t number)
    {
        const auto waiting = unsent_.extract(number);
        const DecodedImage* image = find(number);
        if (waiting.empty() || image == nullptr) {
            return;
        }
        const std::uint32_t most = rows_per_frame(*image);
        std::uint32_t first = 0;
        std::uint32_t count = 0;
        for (const std::uint32_t row : waiting.mapped()) {
            // From here on getImage has yet to come by, and brings them.
            if (is_sending(number) && row >= sending_->next) {
                break;
            }
            if (count != 0 && (row != first + count || count == most)) {
                bench.image(rows_of(*image, first, count));
                count = 0;
            }
            if (count == 0) {
                first = row;
            }
            ++count;
        }
        if (count != 0) {
            bench.image(rows_of(*image, first, count));
        }
    }

    // Goes on until it has caught up with a picture that is still growing.
    void send_asked(Bench& bench)
    {
        if (!sending_ || bench.images_waiting() >= kMostImagesWaiting) {
            return;
        }
        for (std::size_t i = 0; sending_ && i < kImageFramesPerTick; ++i) {
            const DecodedImage& image = *find(sending_->number);
            const std::uint32_t count =
                std::min(rows_per_frame(image), image.height() - sending_->next);
            ImageRows out = count != 0 ? rows_of(image, sending_->next, count)
                                       : end_of(image, image.height());
            out.restart = !std::exchange(sending_->begun, true);
            bench.image(std::move(out));
            sending_->next += count;
            if (count == 0) {
                sending_.reset();
            }
        }
    }

    // The picture is about to go. Its end says that rows are missing, and the
    // client that asks for them hears that it is no longer kept.
    void break_off(Bench& bench)
    {
        ImageRows out = end_of(*find(sending_->number), sending_->next);
        out.restart = !sending_->begun;
        out.flags = kImageLost;
        bench.image(std::move(out));
        sending_.reset();
    }

    // Under the client's vrx and the gateway's number, never the engine's.
    ui::DecodedImageStore store_;
    std::uint32_t last_number_ = 0;
    LiveImages live_;
    std::map<std::uint32_t, std::set<std::uint32_t>> unsent_;
    std::vector<std::uint32_t> unsaid_;  // closed while there was no engine
    std::optional<Sending> sending_;
};

}  // namespace

std::string images_json(const std::vector<ImageItem>& items)
{
    std::vector<std::string> out;
    out.reserve(items.size());
    for (const ImageItem& item : items) {
        JsonObject o;
        o.add_u64("image", item.image);
        add_origin(o, item);
        o.add_u64("height", item.height).add_string("colour", colour_name(item.colour));
        o.add_i64("atMs", item.at_ms);
        if (item.complete) {
            o.add_bool("complete", *item.complete);
        }
        out.push_back(o.str());
    }
    return JsonObject().add_raw("items", json_list(out)).str();
}

std::string image_json(std::uint32_t image) { return JsonObject().add_u64("image", image).str(); }

std::string image_event(const ImageItem& item)
{
    JsonObject o;
    o.add_u64("image", item.image).add_string("state", item.complete ? "close" : "open");
    add_origin(o, item);
    o.add_string("colour", colour_name(item.colour));
    if (item.complete) {
        o.add_u64("height", item.height).add_bool("complete", *item.complete);
    }
    return event("image", o);
}

std::span<const Operation> images_operations() { return kOperations; }

std::unique_ptr<Part> make_images() { return std::make_unique<Images>(); }

}  // namespace revenant::gateway
