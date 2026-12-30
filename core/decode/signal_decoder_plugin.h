// The host side of the signal decoder plugin ABI: finding the DLLs, checking
// them, and handing out one decoder at a time.
//
// core/decode/signal_decoder_abi.h is the contract a plugin implements. The
// policy here is core/decode/vocoder_plugin.h's: scanning cannot fail, a
// missing or refused plugin is a reported condition and not an error, the
// report is never silent, and the folder is as trusted as the executable
// beside it.
//
// What this file does not do is run anything. core/rpc/signal_decoder_run.h
// owns the thread a decoder lives on and what becomes of its audio.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/decode/vocoder_plugin.h"
#include "core/error.h"

namespace revenant::decode {

// One loaded DLL. Opaque for VocoderPluginModule's reasons.
struct SignalDecoderModule;

// The subdirectory name looked for beside the executable.
inline constexpr std::string_view kSignalDecoderDirectoryName = "signal-decoders";

// What a plugin declared, checked and copied out of rv_signal_decoder_desc.
struct SignalDecoderInfo {
    std::string name;
    std::string version;
    std::uint32_t output_rate = 0;
    std::uint32_t output_channels = 0;
    double bandwidth_hz = 0.0;
    double min_rate = 0.0;
    double preferred_rate = 0.0;
    double max_rate = 0.0;

    // Lower case demodulator names, in the plugin's order, as it wrote them.
    std::vector<std::string> modes;

    [[nodiscard]] bool serves(std::string_view mode) const noexcept;
};

// What happened to one candidate file. The fields are VocoderPluginReport's,
// and PluginRefusal is shared with it; OffersNothing is a plugin that names no
// mode at all.
struct SignalDecoderReport {
    std::filesystem::path path;
    bool loaded = false;
    PluginRefusal refusal = PluginRefusal::None;
    std::uint32_t abi_version = 0;
    long long os_error = 0;

    // One sentence naming the cause and the fix. Always set.
    std::string detail;

    // Set when loaded.
    std::optional<SignalDecoderInfo> info;
};

// The rate a decoder is fed at: source_rate / decimation, exactly.
struct SignalDecoderRate {
    std::uint32_t decimation = 1;

    // In lowest terms.
    std::uint64_t numerator = 0;
    std::uint64_t denominator = 1;

    [[nodiscard]] double hz() const noexcept {
        return static_cast<double>(numerator) / static_cast<double>(denominator);
    }
};

// The part of the output rate, centred, that engine::WidebandTap's decimation
// filter leaves flat and free of aliases. Its transition runs from 0.45 to
// 0.55 of the output rate each side of the centre.
inline constexpr double kWidebandTapFlatFraction = 0.9;

// The lowest source_rate / D at or above the preferred rate and inside the
// plugin's range, or else the highest below it inside the range, in either
// case only where the bandwidth fits the flat part of the tap's filter. At a
// decimation of one there is no filter and the whole rate counts.
//
// The refusal is a sentence for the operator, naming the plugin, what it needs
// and what the source delivers. `source_rate` is in whole samples a second.
[[nodiscard]] Expected<SignalDecoderRate> choose_signal_decoder_rate(const SignalDecoderInfo& info,
                                                                     std::int64_t source_rate);

// One block for a decoder. `iq` is interleaved, two floats a frame.
struct SignalDecoderBlock {
    std::span<const float> iq;
    std::uint64_t first_frame = 0;
    std::uint64_t frames_lost = 0;
    std::int64_t center_hz = 0;
    bool gap = false;
    bool retune = false;
};

struct SignalDecoderState {
    bool locked = false;
    bool audio = false;

    // 0 to 1, or negative when the plugin gives none. Never NaN.
    float quality = -1.0F;

    // nullopt when none is chosen.
    std::optional<std::uint32_t> program;
    std::uint32_t program_revision = 0;
    std::uint32_t text_revision = 0;
};

struct SignalDecoderProgram {
    std::uint32_t id = 0;
    std::string name;
};

// Every string is empty where the plugin has nothing for the key, and valid
// UTF-8 whatever the plugin wrote.
struct SignalDecoderText {
    std::string station;
    std::string slogan;
    std::string title;
    std::string artist;
    std::string album;
    std::string genre;
    std::string message;
    std::string status;

    friend bool operator==(const SignalDecoderText&, const SignalDecoderText&) = default;
};

// One open decoder. Not thread safe: everything from open() to the destructor
// happens on one thread, which the ABI promises the plugin.
//
// A failure from any call is final. The plugin broke the contract or said it
// broke, the object refuses every later call with the same sentence, and the
// owner's job is to destroy it.
class SignalDecoder {
public:
    ~SignalDecoder();
    SignalDecoder(const SignalDecoder&) = delete;
    SignalDecoder& operator=(const SignalDecoder&) = delete;

    [[nodiscard]] const SignalDecoderInfo& info() const noexcept { return info_; }

    // Blocks longer than the max_block_frames given to open() are split here.
    [[nodiscard]] Status process(const SignalDecoderBlock& block);

    // Appends everything the plugin holds to `out`, interleaved, at
    // info().output_rate and info().output_channels. A sample that is not
    // finite becomes zero and one outside -1 to +1 is held to it. Stops at
    // ten seconds in one call, so a plugin that never runs dry cannot hang the
    // thread, and fails.
    [[nodiscard]] Status read_audio(std::vector<float>& out);

    [[nodiscard]] Expected<SignalDecoderState> state();
    [[nodiscard]] Expected<std::vector<SignalDecoderProgram>> programs();
    [[nodiscard]] Expected<SignalDecoderText> text();

    // The outer Status is the plugin breaking, as everywhere here. False is an
    // id the plugin has no program for, which is ordinary.
    [[nodiscard]] Expected<bool> select_program(std::uint32_t id);

private:
    friend class SignalDecoderSet;
    SignalDecoder(std::shared_ptr<SignalDecoderModule> module, SignalDecoderInfo info, void* handle,
                  std::uint32_t max_block_frames);
    [[nodiscard]] Status check(std::int32_t code, std::string_view call);
    [[nodiscard]] Status broken(std::string sentence);

    std::shared_ptr<SignalDecoderModule> module_;
    SignalDecoderInfo info_;
    void* handle_ = nullptr;
    std::uint32_t max_block_frames_ = 0;

    // What a block with no samples in it said, kept for the next one that has
    // some: the ABI has no empty block, and a loss can arrive in one.
    bool held_gap_ = false;
    bool held_retune_ = false;
    std::uint64_t held_lost_ = 0;

    // Empty until the plugin fails; then the sentence every later call gives.
    std::string poison_;
};

struct SignalDecoderScanOptions {
    // Configuration's override. Empty means "signal-decoders" beside the
    // executable.
    std::optional<std::filesystem::path> directory;
};

// Loaded modules, under VocoderPluginSet's ownership: a decoder handed out
// keeps its own module mapped.
class SignalDecoderSet {
public:
    SignalDecoderSet() = default;
    ~SignalDecoderSet();
    SignalDecoderSet(const SignalDecoderSet&) = delete;
    SignalDecoderSet& operator=(const SignalDecoderSet&) = delete;
    SignalDecoderSet(SignalDecoderSet&&) noexcept;
    SignalDecoderSet& operator=(SignalDecoderSet&&) noexcept;

    [[nodiscard]] const std::filesystem::path& directory() const noexcept { return directory_; }
    [[nodiscard]] bool directory_present() const noexcept { return directory_present_; }
    [[nodiscard]] std::span<const SignalDecoderReport> reports() const noexcept { return reports_; }
    [[nodiscard]] bool empty() const noexcept { return modules_.empty(); }

    // The line an operator reads. Never empty.
    [[nodiscard]] std::string status_line() const;

    // The loaded plugin a name asks for, or with an empty name the first, in
    // scan order, that serves the mode. Null when there is none, or the named
    // one does not serve the mode.
    [[nodiscard]] const SignalDecoderInfo* find(std::string_view name, std::string_view mode) const;

    // Opens a decoder of the plugin with this name, on the calling thread,
    // which is the thread every later call must be made on. Fails in words
    // when no loaded plugin has the name or it declined.
    [[nodiscard]] Expected<std::unique_ptr<SignalDecoder>> open(std::string_view name,
                                                                const SignalDecoderRate& rate,
                                                                std::int64_t center_hz,
                                                                std::uint32_t max_block_frames) const;

private:
    friend SignalDecoderSet scan_signal_decoders(const SignalDecoderScanOptions& options);

    std::filesystem::path directory_;
    bool directory_present_ = false;
    std::vector<SignalDecoderReport> reports_;
    std::vector<std::shared_ptr<SignalDecoderModule>> modules_;
};

// Scan the directory and load what passes. Cannot fail. Two files declaring
// one name are both loaded and the first in scan order is the one found.
[[nodiscard]] SignalDecoderSet scan_signal_decoders(const SignalDecoderScanOptions& options);

// "signal-decoders" beside the running executable. Empty when the executable's
// own path cannot be determined.
[[nodiscard]] std::filesystem::path default_signal_decoder_directory();

}  // namespace revenant::decode
