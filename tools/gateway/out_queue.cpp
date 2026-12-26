#include "tools/gateway/out_queue.h"

#include <algorithm>
#include <utility>

namespace revenant::gateway {

void OutQueue::json(std::string_view text)
{
    if (overflowed_) {
        return;
    }
    Bytes frame = encode_json_frame(text);
    json_bytes_ += frame.size();
    json_.push_back(std::move(frame));
    overflowed_ = json_.size() > kMaxJsonQueued || json_bytes_ > kMaxJsonBytes;
}

void OutQueue::sound(const SoundPacket& packet)
{
    sound_.push_back(encode_frame(FrameType::Sound, encode_sound(packet)));
    while (sound_.size() > kMaxSoundQueued) {
        sound_.pop_front();
        ++counters_.sound_dropped;
    }
}

void OutQueue::row(SpectrumRow row)
{
    const auto it = rows_.find(row.view);
    if (it == rows_.end()) {
        rows_.emplace(row.view, std::move(row));
        return;
    }
    row.flags |= kRowGap;
    it->second = std::move(row);
    ++counters_.rows_replaced;
}

void OutQueue::passband(const PassbandRow& row)
{
    const auto [it, fresh] = passbands_.insert_or_assign(
        row.vrx, encode_frame(FrameType::Passband, encode_passband(row)));
    static_cast<void>(it);
    if (!fresh) {
        ++counters_.rows_replaced;
    }
}

void OutQueue::history(SpectrumRow row)
{
    row.flags |= kRowHistory;
    pictures_.push_back({encode_frame(FrameType::Spectrum, encode_spectrum(row)), true});
    ++history_waiting_;
}

void OutQueue::image(ImageRows rows)
{
    if (rows.restart) {
        lossy_.erase(rows.image);
    }
    if (rows.rows != 0 && image_bytes_ + rows.px.size() > kMaxImageBytes) {
        lossy_.insert(rows.image);
        return;
    }
    if (lossy_.erase(rows.image) != 0) {
        rows.flags |= kImageLost;
    }
    Bytes frame = encode_frame(FrameType::Image, encode_image(rows));
    image_bytes_ += frame.size();
    pictures_.push_back({std::move(frame), false});
}

void OutQueue::forget_view(std::uint8_t view) { rows_.erase(view); }

void OutQueue::forget_passband(std::uint32_t vrx) { passbands_.erase(vrx); }

void OutQueue::forget_pictures()
{
    rows_.clear();
    passbands_.clear();
    pictures_.clear();
    history_waiting_ = 0;
    image_bytes_ = 0;
    lossy_.clear();
}

bool OutQueue::empty() const
{
    return sound_.empty() && json_.empty() && rows_.empty() && passbands_.empty() &&
           pictures_.empty();
}

std::optional<Bytes> OutQueue::next()
{
    if (!empty()) {
        ++taken_;
    }
    const auto pop = [](std::deque<Bytes>& queue) {
        Bytes frame = std::move(queue.front());
        queue.pop_front();
        return frame;
    };
    if (!sound_.empty()) {
        ++counters_.sound_sent;
        return pop(sound_);
    }
    if (!json_.empty()) {
        json_bytes_ -= json_.front().size();
        return pop(json_);
    }
    // Live rows before history, views and passbands by turns: with several
    // open, the one that happens to sort first must not starve the others.
    const bool take_passband = !passbands_.empty() && (rows_.empty() || passband_turn_);
    if (take_passband) {
        passband_turn_ = false;
        auto it = passbands_.upper_bound(last_passband_);
        if (it == passbands_.end()) {
            it = passbands_.begin();
        }
        last_passband_ = it->first;
        Bytes frame = std::move(it->second);
        passbands_.erase(it);
        ++counters_.rows_sent;
        return frame;
    }
    if (!rows_.empty()) {
        passband_turn_ = true;
        auto it = rows_.upper_bound(last_view_);
        if (it == rows_.end()) {
            it = rows_.begin();
        }
        last_view_ = it->first;
        Bytes frame = encode_frame(FrameType::Spectrum, encode_spectrum(it->second));
        rows_.erase(it);
        ++counters_.rows_sent;
        return frame;
    }
    if (!pictures_.empty()) {
        Picture picture = std::move(pictures_.front());
        pictures_.pop_front();
        if (picture.history) {
            --history_waiting_;
        } else {
            image_bytes_ -= picture.frame.size();
        }
        return std::move(picture.frame);
    }
    return std::nullopt;
}

void RowRate::observe(std::uint64_t replaced, Clock::time_point now)
{
    using namespace std::chrono_literals;
    const bool lost = replaced != replaced_;
    replaced_ = replaced;
    if (lost) {
        clean_since_.reset();
        if (!losing_since_) {
            losing_since_ = now;
        } else if (now - *losing_since_ >= 1s && rate_ > kLeast) {
            rate_ /= 2.0;
            losing_since_ = now;
        }
        return;
    }
    losing_since_.reset();
    if (!clean_since_) {
        clean_since_ = now;
    } else if (now - *clean_since_ >= 5s && rate_ < kFull) {
        rate_ *= 2.0;
        clean_since_ = now;
    }
}

}  // namespace revenant::gateway
