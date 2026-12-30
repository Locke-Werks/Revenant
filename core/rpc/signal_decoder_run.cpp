#include "core/rpc/signal_decoder_run.h"

#include <algorithm>
#include <exception>
#include <utility>

#include "core/thread_role.h"

namespace revenant::rpc {

SignalDecoderRun::SignalDecoderRun(Config config)
    : config_(std::move(config)),
      mixer_(config_.info.output_rate, config_.info.output_channels, config_.audio_rate) {
    status_.on = true;
    status_.plugin = config_.info.name;
    status_.sample_rate = config_.rate.hz();
    center_ = config_.center_hz;
    thread_ = std::thread([this] { run(); });
}

SignalDecoderRun::~SignalDecoderRun() {
    request_stop();
    if (thread_.joinable()) {
        thread_.join();
    }
}

void SignalDecoderRun::request_stop() {
    {
        const std::scoped_lock held(lock_);
        stopping_ = true;
        queue_.clear();
        queued_frames_ = 0;
    }
    mixer_.close();
    wake_.notify_all();
}

void SignalDecoderRun::feed(const engine::WidebandChunk& chunk) {
    const std::uint64_t frames = chunk.frames();
    // A centre the source has only now learned is not a move.
    if (chunk.retuned ||
        (started_ && chunk.center != 0 && center_ != 0 && chunk.center != center_)) {
        retune_owed_ = true;
    }
    center_ = chunk.center;

    // A chunk that only reports a loss needs nothing: the next one's start
    // says the same.
    if (frames == 0 || finished()) {
        return;
    }

    const std::scoped_lock held(lock_);
    if (stopping_) {
        return;
    }
    if (!blocked_.empty()) {
        return;
    }
    if (resumed_) {
        resumed_ = false;
        retune_owed_ = started_;
    }
    if (!started_) {
        // The first block starts the plugin's count, and is no retune.
        started_ = true;
        base_ = chunk.start;
        next_ = 0;
        retune_owed_ = false;
    }

    const std::size_t limit =
        std::max(static_cast<std::size_t>(kSignalQueueSeconds * config_.rate.hz()),
                 static_cast<std::size_t>(frames));
    if (queued_frames_ + frames > limit) {
        // The next block to get in sees the gap in the count.
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    const std::uint64_t first = chunk.start - base_;
    const std::uint64_t lost = first - next_;
    const bool retune = std::exchange(retune_owed_, false);
    next_ = first + frames;
    queued_frames_ += frames;

    // The tap's chunks are a few milliseconds each. A plugin that is behind
    // gets what waits in as few calls as it allows, since the cost of a call
    // may be what put it behind.
    if (!queue_.empty() && lost == 0 && !retune && queue_.back().center == chunk.center &&
        queue_.back().iq.size() / 2 + frames <= kSignalMaxBlockFrames) {
        queue_.back().iq.insert(queue_.back().iq.end(), chunk.iq.begin(), chunk.iq.end());
        return;
    }

    Block block;
    if (!spare_.empty()) {
        block.iq = std::move(spare_.back());
        spare_.pop_back();
    }
    block.iq.assign(chunk.iq.begin(), chunk.iq.end());
    block.first = first;
    block.lost = lost;
    block.center = chunk.center;
    block.retune = retune;
    queue_.push_back(std::move(block));
    wake_.notify_one();
}

bool SignalDecoderRun::mix(std::span<const float> own, std::uint32_t channels, std::uint32_t rate,
                           bool open, std::vector<float>& out) {
    if (rate != config_.audio_rate) {
        out.assign(own.begin(), own.end());
        return false;
    }
    return mixer_.mix(own, channels, open, out);
}

void SignalDecoderRun::set_blocked(std::string why) {
    {
        const std::scoped_lock held(lock_);
        if (why == blocked_) {
            return;
        }
        resumed_ = why.empty();
        blocked_ = std::move(why);
        block_changed_ = true;
        if (!blocked_.empty()) {
            queue_.clear();
            queued_frames_ = 0;
        }
    }
    wake_.notify_one();
}

bool SignalDecoderRun::select(std::uint32_t program) {
    {
        const std::scoped_lock held(lock_);
        const bool known =
            std::any_of(status_.programs.begin(), status_.programs.end(),
                        [program](const SignalDecoderProgram& p) { return p.id == program; });
        if (!known) {
            return false;
        }
        wanted_ = program;
    }
    wake_.notify_one();
    return true;
}

SignalDecoderStatus SignalDecoderRun::status() const {
    const std::scoped_lock held(lock_);
    SignalDecoderStatus out = status_;
    out.audible = out.on && mixer_.audible();
    out.blocks_dropped = dropped_.load(std::memory_order_relaxed);
    if (out.on && !blocked_.empty()) {
        out.note = blocked_;
    }
    return out;
}

void SignalDecoderRun::fail_with(std::string why) {
    const std::scoped_lock held(lock_);
    status_ = {};
    status_.plugin = config_.info.name;
    status_.fault = std::move(why);
    queue_.clear();
    queued_frames_ = 0;
}

void SignalDecoderRun::run() {
    describe_this_thread(L"revenant signal decoder", ThreadClass::Display);

    // Opened here and not by the caller, because a plugin may take its time
    // and the caller is the loop every client is served on.
    {
        auto opened = config_.set->open(config_.info.name, config_.rate, config_.center_hz,
                                        kSignalMaxBlockFrames);
        if (!opened) {
            fail_with(opened.error().message);
        } else {
            decode::SignalDecoder& decoder = **opened;
            Status fine = refresh(decoder);
            while (fine) {
                Block block;
                std::optional<std::uint32_t> wanted;
                bool cleared = false;
                {
                    std::unique_lock held(lock_);
                    wake_.wait(held, [this] {
                        return stopping_ || !queue_.empty() || wanted_ || block_changed_;
                    });
                    if (stopping_) {
                        break;
                    }
                    wanted = std::exchange(wanted_, std::nullopt);
                    cleared = std::exchange(block_changed_, false) && !blocked_.empty();
                    if (cleared) {
                        // Nothing it last said is true of where the receiver is
                        // now, and it will hear a retune before anything else.
                        SignalDecoderStatus empty;
                        empty.on = true;
                        empty.plugin = config_.info.name;
                        empty.sample_rate = config_.rate.hz();
                        status_ = std::move(empty);
                    } else if (!queue_.empty()) {
                        block = std::move(queue_.front());
                        queue_.pop_front();
                        queued_frames_ -= block.iq.size() / 2;
                    }
                }
                if (cleared) {
                    mixer_.flush(false);
                    had_audio_ = false;
                    program_revision_.reset();
                    text_revision_.reset();
                    continue;
                }
                if (wanted) {
                    auto chosen = decoder.select_program(*wanted);
                    if (!chosen) {
                        fine = std::unexpected(chosen.error());
                        break;
                    }
                    if (*chosen) {
                        mixer_.flush(true);
                        // The new program starts without audio, which is not
                        // the old one losing it: the silence stands.
                        had_audio_ = false;
                    }
                    fine = refresh(decoder);
                }
                if (fine && !block.iq.empty()) {
                    fine = decode_one(decoder, block);
                    const std::scoped_lock held(lock_);
                    if (spare_.size() < 8) {
                        spare_.push_back(std::move(block.iq));
                    }
                }
            }
            if (!fine) {
                fail_with(fine.error().message);
            }
        }
        // The plugin's handle closes here, on the thread it was opened on.
    }

    // Whoever is listening is faded back to the receiver's own audio.
    mixer_.close();
    finished_.store(true, std::memory_order_release);
}

Status SignalDecoderRun::decode_one(decode::SignalDecoder& decoder, const Block& block) {
    if (block.retune) {
        mixer_.flush(false);
        had_audio_ = false;
    }
    decode::SignalDecoderBlock in;
    in.iq = block.iq;
    in.first_frame = block.first;
    in.frames_lost = block.lost;
    in.center_hz = block.center;
    in.gap = block.lost != 0;
    in.retune = block.retune;
    if (auto done = decoder.process(in); !done) {
        return done;
    }
    pcm_.clear();
    if (auto read = decoder.read_audio(pcm_); !read) {
        return read;
    }
    return refresh(decoder);
}

// Reads what the decoder says of itself, and lets its audio through or not.
Status SignalDecoderRun::refresh(decode::SignalDecoder& decoder) {
    auto state = decoder.state();
    if (!state) {
        return std::unexpected(state.error());
    }

    if (state->audio) {
        mixer_.push(pcm_);
    } else {
        if (had_audio_) {
            mixer_.flush(false);
        }
        if (!state->locked) {
            mixer_.release_hold();
        }
    }
    had_audio_ = state->audio;
    pcm_.clear();

    std::optional<std::vector<decode::SignalDecoderProgram>> programs;
    if (program_revision_ != state->program_revision) {
        auto read = decoder.programs();
        if (!read) {
            return std::unexpected(read.error());
        }
        programs = std::move(*read);
        program_revision_ = state->program_revision;
    }
    std::optional<decode::SignalDecoderText> text;
    if (text_revision_ != state->text_revision) {
        auto read = decoder.text();
        if (!read) {
            return std::unexpected(read.error());
        }
        text = std::move(*read);
        text_revision_ = state->text_revision;
    }

    const std::scoped_lock held(lock_);
    status_.locked = state->locked;
    status_.quality = state->quality;
    status_.program = state->program;
    if (programs) {
        status_.programs.clear();
        for (decode::SignalDecoderProgram& program : *programs) {
            status_.programs.push_back({program.id, std::move(program.name)});
        }
    }
    if (text) {
        status_.station = std::move(text->station);
        status_.slogan = std::move(text->slogan);
        status_.title = std::move(text->title);
        status_.artist = std::move(text->artist);
        status_.album = std::move(text->album);
        status_.genre = std::move(text->genre);
        status_.message = std::move(text->message);
        status_.note = std::move(text->status);
    }
    return {};
}

}  // namespace revenant::rpc
