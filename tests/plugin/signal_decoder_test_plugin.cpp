// A signal decoder plugin for the test suite, built several times with one
// defect each, so the real loader and the real host are driven against real
// DLLs.
//
// The defects, one per build, by compile definition:
//
//   RV_TEST_SIGNAL_OMIT_GET_TEXT   exports no revenant_signal_decoder_get_text
//   RV_TEST_SIGNAL_ABI_VERSION=n   reports ABI version n
//   RV_TEST_SIGNAL_DESCRIBE_FAILS  describe returns ERR_ARGUMENT
//   RV_TEST_SIGNAL_NAN_BANDWIDTH   describe gives a bandwidth that is NaN
//   RV_TEST_SIGNAL_NO_MODES        describe names no mode
//   RV_TEST_SIGNAL_REFUSE_CREATE   create returns NULL
//   RV_TEST_SIGNAL_SLOW            process sleeps 200 ms a block
//   RV_TEST_SIGNAL_FAILS           process takes 20 blocks and fails after
//   RV_TEST_SIGNAL_OVERRUN_REPORT  read_audio claims one frame over capacity
//   RV_TEST_SIGNAL_BAD_TEXT        TITLE is not UTF-8 and not terminated
//   RV_TEST_SIGNAL_TOO_FAST        needs a rate no ordinary source has
//
// With none of them it is the good plugin. It decodes nothing real: it calls
// a carrier a signal and makes up the rest, so that what it hands over is
// known exactly.
//
//   - It locks once blocks with a mean power above 1e-4 have added up to
//     50 ms in a row, and unlocks after 50 ms of blocks that are not.
//   - The block that completes the lock is the first that makes audio, and
//     the one that ends it makes none. Audio still held is dropped then.
//   - Audio is frames * 44100 / rate with the remainder carried, handed over
//     only in whole pieces of 4410 frames. The tone's phase runs on through a
//     gap and through a change of program, and starts at zero on each lock.
//   - The program list appears at the first lock, outlives a lost lock and
//     goes at a RETUNE. Until it appears no program can be selected.
//
// It also checks the host. A call from a thread other than create's, a block
// that is empty or over max_block_frames, or one that does not follow the
// block before it, and process returns ERR_INTERNAL from then on. The one
// thing it cannot report is destroy on the wrong thread, since nothing is
// called after that.
//
// Built by this toolchain, so /MT like the host, which means these cannot
// show the cross-CRT heap fault the ABI's caller-allocates rule prevents.
// tests/decode/vocoder_test_plugin.cpp says the same of its own fixtures.

#define RV_SIGNAL_DECODER_BUILDING_PLUGIN
#include "core/decode/signal_decoder_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#ifndef RV_TEST_SIGNAL_ABI_VERSION
#define RV_TEST_SIGNAL_ABI_VERSION RV_SIGNAL_DECODER_ABI_VERSION
#endif

namespace {

constexpr std::uint32_t kOutputRate = 44'100;
constexpr std::uint32_t kChannels = 2;
constexpr std::size_t kPieceFrames = 4'410;

// 50 ms, as a division of a second.
constexpr std::uint64_t kLockDivisor = 20;
constexpr double kLockPower = 1e-4;

#ifdef RV_TEST_SIGNAL_TOO_FAST
constexpr double kBandwidthHz = 40e6;
constexpr double kMinRate = 50e6;
constexpr double kPreferredRate = 50e6;
constexpr double kMaxRate = 100e6;
#else
constexpr double kBandwidthHz = 200'000.0;
constexpr double kMinRate = 240'000.0;
constexpr double kPreferredRate = 250'000.0;
constexpr double kMaxRate = 1'000'000.0;
#endif

struct Program {
    std::uint32_t id;
    const char* name;

    // Zero is silence.
    std::uint32_t tone_hz;
};

constexpr std::uint32_t kDefaultProgram = 1;
constexpr std::array<Program, 3> kPrograms{{
    {1, "Test One", 1'000},
    {2, "Test Two", 2'000},
    {7, "Silent", 0},
}};

}  // namespace

// The behaviour lives in members rather than free functions because a build
// that leaves an export out would leave a free helper unreferenced, and that
// is a warning.
struct rv_signal_decoder {
    std::thread::id thread;
    std::uint32_t max_block_frames = 0;
    std::uint64_t rate_numerator = 0;
    std::uint64_t rate_denominator = 1;
    std::int64_t center_hz = 0;

    // Atomic because the call that sets it may be the one on a wrong thread.
    std::atomic<bool> host_broke{false};

    bool any_block = false;
    std::uint64_t next_frame = 0;
    std::uint64_t blocks = 0;

    bool locked = false;

    // Frames in a row that argue against the present lock state.
    std::uint64_t run_frames = 0;

    bool programs_known = false;
    std::uint32_t program = kDefaultProgram;
    std::uint32_t program_revision = 0;
    std::uint32_t text_revision = 0;
    std::uint64_t gaps = 0;
    std::uint64_t retunes = 0;

    // What is left of the division by the rate, in units of 1 / numerator of
    // an output frame.
    std::uint64_t remainder = 0;

    // Output frames since the lock, modulo one second. Every tone is a whole
    // number of hertz, so a second holds whole cycles and wrapping there does
    // not break the phase.
    std::uint32_t tone_frame = 0;

    // The piece being filled, and the whole pieces waiting to be read.
    std::vector<float> filling;
    std::vector<float> ready;

    [[nodiscard]] bool on_own_thread() noexcept
    {
        if (std::this_thread::get_id() == thread) {
            return true;
        }
        host_broke = true;
        return false;
    }

    [[nodiscard]] bool block_is_sound(const rv_signal_decoder_block& block) const noexcept
    {
        if (block.frame_count == 0 || block.frame_count > max_block_frames) {
            return false;
        }
        const bool retune = (block.flags & RV_SIGNAL_DECODER_BLOCK_RETUNE) != 0;
        return !any_block || retune || block.first_frame == next_frame + block.frames_lost;
    }

    void drop_audio() noexcept
    {
        filling.clear();
        ready.clear();
    }

    void set_locked(bool now) noexcept
    {
        locked = now;
        run_frames = 0;
        remainder = 0;
        tone_frame = 0;
        drop_audio();
        ++text_revision;
        if (now && !programs_known) {
            programs_known = true;
            ++program_revision;
        }
    }

    void take_flags(const rv_signal_decoder_block& block) noexcept
    {
        bool changed = false;
        if ((block.flags & RV_SIGNAL_DECODER_BLOCK_GAP) != 0) {
            ++gaps;
            changed = true;
        }
        if ((block.flags & RV_SIGNAL_DECODER_BLOCK_RETUNE) != 0) {
            ++retunes;
            changed = true;
            set_locked(false);
            program = kDefaultProgram;
            if (programs_known) {
                programs_known = false;
                ++program_revision;
            }
        }
        if (block.center_hz != center_hz) {
            center_hz = block.center_hz;
            changed = true;
        }
        if (changed) {
            ++text_revision;
        }
    }

    void follow_carrier(const rv_signal_decoder_block& block) noexcept
    {
        double sum = 0.0;
        const std::size_t floats = std::size_t{block.frame_count} * 2;
        for (std::size_t i = 0; i < floats; ++i) {
            const double value = block.iq[i];
            sum += value * value;
        }
        const bool carrier = sum / static_cast<double>(block.frame_count) > kLockPower;
        if (carrier == locked) {
            run_frames = 0;
            return;
        }
        run_frames += block.frame_count;
        if (run_frames * rate_denominator * kLockDivisor >= rate_numerator) {
            set_locked(carrier);
        }
    }

    void make_audio(std::uint32_t input_frames)
    {
        std::uint32_t tone_hz = 0;
        for (const Program& each : kPrograms) {
            if (each.id == program) {
                tone_hz = each.tone_hz;
            }
        }

        remainder += std::uint64_t{input_frames} * kOutputRate * rate_denominator;
        const std::uint64_t frames = remainder / rate_numerator;
        remainder %= rate_numerator;

        for (std::uint64_t i = 0; i < frames; ++i) {
            const std::uint64_t cycle = std::uint64_t{tone_frame} * tone_hz % kOutputRate;
            const double phase =
                2.0 * std::numbers::pi * static_cast<double>(cycle) / kOutputRate;
            const float value = static_cast<float>(0.25 * std::sin(phase));
            filling.push_back(value);
            filling.push_back(value);
            tone_frame = (tone_frame + 1) % kOutputRate;
            if (filling.size() == kPieceFrames * kChannels) {
                ready.insert(ready.end(), filling.begin(), filling.end());
                filling.clear();
            }
        }
    }

    [[nodiscard]] std::int32_t text_for(std::uint32_t key, std::string& text) const
    {
        switch (key) {
            case RV_SIGNAL_DECODER_TEXT_STATUS:
                text = "gaps " + std::to_string(gaps) + " retunes " + std::to_string(retunes) +
                       " rate " + std::to_string(rate_numerator) + "/" +
                       std::to_string(rate_denominator) + " center " + std::to_string(center_hz);
                return RV_SIGNAL_DECODER_OK;
            case RV_SIGNAL_DECODER_TEXT_STATION:
                text = "Test Station";
                break;
            case RV_SIGNAL_DECODER_TEXT_TITLE:
                text = "Title " + std::to_string(program);
                break;
            case RV_SIGNAL_DECODER_TEXT_ARTIST:
                text = "Test Artist";
                break;
            case RV_SIGNAL_DECODER_TEXT_SLOGAN:
            case RV_SIGNAL_DECODER_TEXT_ALBUM:
            case RV_SIGNAL_DECODER_TEXT_MESSAGE:
                return RV_SIGNAL_DECODER_NOT_SET;
            default:
                // GENRE is among these on purpose: a host has to live with a
                // plugin that has never heard of a key.
                return RV_SIGNAL_DECODER_ERR_UNSUPPORTED;
        }
        return locked ? RV_SIGNAL_DECODER_OK : RV_SIGNAL_DECODER_NOT_SET;
    }
};

extern "C" {

RV_SIGNAL_DECODER_EXPORT std::uint32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_abi_version(void)
{
    return RV_TEST_SIGNAL_ABI_VERSION;
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_describe(rv_signal_decoder_desc* out_desc)
{
#ifdef RV_TEST_SIGNAL_DESCRIBE_FAILS
    static_cast<void>(out_desc);
    return RV_SIGNAL_DECODER_ERR_ARGUMENT;
#else
    try {
        if (out_desc == nullptr || out_desc->struct_size != sizeof(rv_signal_decoder_desc)) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        out_desc->output_sample_rate = kOutputRate;
        out_desc->output_channels = kChannels;
        out_desc->reserved0 = 0;
#ifdef RV_TEST_SIGNAL_NAN_BANDWIDTH
        out_desc->bandwidth_hz = std::numeric_limits<double>::quiet_NaN();
#else
        out_desc->bandwidth_hz = kBandwidthHz;
#endif
        out_desc->min_sample_rate = kMinRate;
        out_desc->preferred_sample_rate = kPreferredRate;
        out_desc->max_sample_rate = kMaxRate;
        std::snprintf(out_desc->name, sizeof(out_desc->name), "test-signal");
        std::snprintf(out_desc->version, sizeof(out_desc->version), "1.0");
#ifdef RV_TEST_SIGNAL_NO_MODES
        out_desc->modes[0] = '\0';
#else
        std::snprintf(out_desc->modes, sizeof(out_desc->modes), "wfm nfm");
#endif
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
#endif
}

RV_SIGNAL_DECODER_EXPORT rv_signal_decoder* RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_create(const rv_signal_decoder_config* config)
{
#ifdef RV_TEST_SIGNAL_REFUSE_CREATE
    static_cast<void>(config);
    return nullptr;
#else
    try {
        if (config == nullptr || config->struct_size != sizeof(rv_signal_decoder_config) ||
            config->max_block_frames == 0 || config->rate_denominator == 0) {
            return nullptr;
        }
        // The host promised a rate inside the range describe gave.
        const double rate = static_cast<double>(config->rate_numerator) /
                            static_cast<double>(config->rate_denominator);
        if (rate < kMinRate || rate > kMaxRate) {
            return nullptr;
        }

        auto* self = new (std::nothrow) rv_signal_decoder;
        if (self == nullptr) {
            return nullptr;
        }
        self->thread = std::this_thread::get_id();
        self->max_block_frames = config->max_block_frames;
        self->rate_numerator = config->rate_numerator;
        self->rate_denominator = config->rate_denominator;
        self->center_hz = config->center_hz;
        return self;
    } catch (...) {
        return nullptr;
    }
#endif
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_process(rv_signal_decoder* self, const rv_signal_decoder_block* block)
{
    try {
        if (self == nullptr || block == nullptr ||
            block->struct_size != sizeof(rv_signal_decoder_block)) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread() || self->host_broke) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        if (!self->block_is_sound(*block)) {
            self->host_broke = true;
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        if (block->iq == nullptr) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        self->any_block = true;
        self->next_frame = block->first_frame + block->frame_count;
        ++self->blocks;

#ifdef RV_TEST_SIGNAL_SLOW
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
#endif
#ifdef RV_TEST_SIGNAL_FAILS
        if (self->blocks > 20) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
#endif

        self->take_flags(*block);
        self->follow_carrier(*block);
        if (self->locked) {
            self->make_audio(block->frame_count);
        }
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_read_audio(rv_signal_decoder* self, float* out,
                                   std::uint32_t capacity_frames, std::uint32_t* out_frames)
{
    try {
        if (out_frames == nullptr) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        *out_frames = 0;
        if (self == nullptr || out == nullptr) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread()) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
#ifdef RV_TEST_SIGNAL_OVERRUN_REPORT
        // Only the count lies. Writing past the buffer would corrupt the test
        // process instead of showing what the host does about the count.
        std::fill_n(out, std::size_t{capacity_frames} * kChannels, 0.0F);
        *out_frames = capacity_frames + 1;
        return RV_SIGNAL_DECODER_OK;
#else
        const std::size_t frames =
            std::min<std::size_t>(capacity_frames, self->ready.size() / kChannels);
        const auto end =
            self->ready.begin() + static_cast<std::ptrdiff_t>(frames * kChannels);
        std::copy(self->ready.begin(), end, out);
        self->ready.erase(self->ready.begin(), end);
        *out_frames = static_cast<std::uint32_t>(frames);
        return RV_SIGNAL_DECODER_OK;
#endif
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_status(rv_signal_decoder* self, rv_signal_decoder_status* out_status)
{
    try {
        if (self == nullptr || out_status == nullptr ||
            out_status->struct_size != sizeof(rv_signal_decoder_status)) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread()) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        out_status->flags =
            self->locked ? RV_SIGNAL_DECODER_STATUS_LOCKED | RV_SIGNAL_DECODER_STATUS_AUDIO : 0U;
        out_status->quality = self->locked ? 0.9F : 0.1F;
        out_status->current_program = self->program;
        out_status->program_revision = self->program_revision;
        out_status->text_revision = self->text_revision;
        out_status->reserved0 = 0;
        out_status->reserved1 = 0;
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_program(rv_signal_decoder* self, std::uint32_t index,
                                    rv_signal_decoder_program* out_program)
{
    try {
        if (self == nullptr || out_program == nullptr ||
            out_program->struct_size != sizeof(rv_signal_decoder_program)) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread()) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        if (!self->programs_known || index >= kPrograms.size()) {
            return RV_SIGNAL_DECODER_NO_MORE;
        }
        const Program& program = kPrograms[index];
        out_program->id = program.id;
        out_program->reserved0 = 0;
        out_program->reserved1 = 0;
        std::snprintf(out_program->name, sizeof(out_program->name), "%s", program.name);
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}

RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_select_program(rv_signal_decoder* self, std::uint32_t program_id)
{
    try {
        if (self == nullptr) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread()) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        const bool known = self->programs_known &&
                           std::any_of(kPrograms.begin(), kPrograms.end(),
                                       [program_id](const Program& each) {
                                           return each.id == program_id;
                                       });
        if (!known) {
            return RV_SIGNAL_DECODER_ERR_NO_PROGRAM;
        }
        self->program = program_id;
        self->drop_audio();
        ++self->text_revision;
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}

#ifndef RV_TEST_SIGNAL_OMIT_GET_TEXT
RV_SIGNAL_DECODER_EXPORT std::int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_text(rv_signal_decoder* self, std::uint32_t key, char* out,
                                 std::uint32_t capacity)
{
    try {
        if (self == nullptr || out == nullptr || capacity == 0) {
            return RV_SIGNAL_DECODER_ERR_ARGUMENT;
        }
        if (!self->on_own_thread()) {
            return RV_SIGNAL_DECODER_ERR_INTERNAL;
        }
        std::string text;
        const std::int32_t code = self->text_for(key, text);
        if (code != RV_SIGNAL_DECODER_OK) {
            return code;
        }
#ifdef RV_TEST_SIGNAL_BAD_TEXT
        if (key == RV_SIGNAL_DECODER_TEXT_TITLE) {
            // A byte that is never UTF-8, then a lead byte with no
            // continuation, over and over to the last byte of the buffer.
            constexpr std::array<unsigned char, 4> kBad{0x42, 0xFF, 0xC3, 0x28};
            for (std::uint32_t i = 0; i < capacity; ++i) {
                out[i] = static_cast<char>(kBad[i % kBad.size()]);
            }
            return RV_SIGNAL_DECODER_OK;
        }
#endif
        // All of it is ASCII, so any cut is between two characters.
        const std::size_t length = std::min<std::size_t>(text.size(), capacity - 1);
        std::memcpy(out, text.data(), length);
        out[length] = '\0';
        return RV_SIGNAL_DECODER_OK;
    } catch (...) {
        return RV_SIGNAL_DECODER_ERR_INTERNAL;
    }
}
#endif

RV_SIGNAL_DECODER_EXPORT void RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_destroy(rv_signal_decoder* self)
{
    try {
        delete self;
    } catch (...) {
        // Nothing to report it to: destroy returns nothing.
        return;
    }
}

}  // extern "C"
