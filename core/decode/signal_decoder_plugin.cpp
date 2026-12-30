// The host side of the signal decoder plugin ABI.
//
// core/decode/signal_decoder_plugin.h states the policy and
// core/decode/vocoder_plugin.cpp is the model for how it is carried out: the
// same loading flags, the same order of checks, and every refusal a sentence
// the host wrote itself from a number the plugin returned.
//
// The difference is text. A vocoder hands over one name, and this kind of
// plugin hands over programs and titles that came off the air. All of it goes
// through clean_text() before anything else sees it, because it ends up in a
// client that is entitled to valid UTF-8 on one line.

#include "core/decode/signal_decoder_plugin.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <iterator>
#include <limits>
#include <numeric>
#include <utility>

#include "core/decode/signal_decoder_abi.h"
#include "core/plugin/dll_scan.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace revenant::decode {

// ---------------------------------------------------------------------------
// The loaded module
// ---------------------------------------------------------------------------

struct SignalDecoderModule {
    std::filesystem::path path;

#ifdef _WIN32
    HMODULE handle = nullptr;
#endif

    rv_signal_decoder_describe_fn describe = nullptr;
    rv_signal_decoder_create_fn create = nullptr;
    rv_signal_decoder_process_fn process = nullptr;
    rv_signal_decoder_read_audio_fn read_audio = nullptr;
    rv_signal_decoder_get_status_fn get_status = nullptr;
    rv_signal_decoder_get_program_fn get_program = nullptr;
    rv_signal_decoder_select_program_fn select_program = nullptr;
    rv_signal_decoder_get_text_fn get_text = nullptr;
    rv_signal_decoder_destroy_fn destroy = nullptr;

    SignalDecoderInfo info;

    SignalDecoderModule() = default;

    SignalDecoderModule(const SignalDecoderModule&) = delete;
    SignalDecoderModule& operator=(const SignalDecoderModule&) = delete;

    ~SignalDecoderModule()
    {
#ifdef _WIN32
        if (handle != nullptr) {
            FreeLibrary(handle);
        }
#endif
    }
};

namespace {

// The struct layouts are the ABI, so a size that moves without
// RV_SIGNAL_DECODER_ABI_VERSION moving is a silent incompatibility.
static_assert(sizeof(rv_signal_decoder_desc) == 208,
              "rv_signal_decoder_desc is part of the plugin ABI; changing its size is an ABI break");
static_assert(sizeof(rv_signal_decoder_config) == 40,
              "rv_signal_decoder_config is part of the plugin ABI; changing its size is an ABI "
              "break");
static_assert(sizeof(void*) != 8 || sizeof(rv_signal_decoder_block) == 48,
              "rv_signal_decoder_block is part of the plugin ABI; changing its size is an ABI "
              "break");
static_assert(sizeof(rv_signal_decoder_status) == 32,
              "rv_signal_decoder_status is part of the plugin ABI; changing its size is an ABI "
              "break");
static_assert(sizeof(rv_signal_decoder_program) == 80,
              "rv_signal_decoder_program is part of the plugin ABI; changing its size is an ABI "
              "break");

// Room for one text, terminator included.
constexpr std::size_t kTextCapacity = 512;

// Frames asked for in one read_audio call, and the most taken in one drain.
constexpr std::uint32_t kReadFrames = 4096;
constexpr std::uint64_t kMaxReadSeconds = 10;

// The default is there because the set of codes is open: a plugin can return a
// number this build has no name for, and the caller prints the number beside
// this sentence.
[[nodiscard]] std::string abi_status_text(std::int32_t code)
{
    switch (code) {
        case RV_SIGNAL_DECODER_OK:
            return "success";
        case RV_SIGNAL_DECODER_NO_MORE:
            return "no more entries";
        case RV_SIGNAL_DECODER_NOT_SET:
            return "there is nothing for that key now";
        case RV_SIGNAL_DECODER_ERR_ARGUMENT:
            return "the plugin rejected the arguments, usually a struct size it does not accept";
        case RV_SIGNAL_DECODER_ERR_NO_PROGRAM:
            return "the plugin has no program with that id";
        case RV_SIGNAL_DECODER_ERR_UNSUPPORTED:
            return "the plugin does not provide what was asked for";
        case RV_SIGNAL_DECODER_ERR_INTERNAL:
            return "the plugin reported an internal failure and said no more";
        default:
            return "a code this build of Revenant has no name for";
    }
}

// Valid UTF-8 on one line, whatever the plugin left in the array. Reads no
// further than the capacity, terminated or not. A byte that is not part of a
// well formed character is dropped, which also takes care of a character the
// plugin cut in half at the end of the array.
[[nodiscard]] std::string clean_text(const char* data, std::size_t capacity)
{
    const char* const end = std::find(data, data + capacity, '\0');
    const std::string_view raw(data, static_cast<std::size_t>(end - data));
    const auto byte = [raw](std::size_t at) {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(raw[at]));
    };

    std::string out;
    out.reserve(raw.size());
    std::size_t at = 0;
    while (at < raw.size()) {
        const std::uint32_t lead = byte(at);
        std::size_t length = 0;
        std::uint32_t code = 0;
        std::uint32_t lowest = 0;
        if (lead < 0x80U) {
            length = 1;
            code = lead;
        } else if ((lead & 0xE0U) == 0xC0U) {
            length = 2;
            code = lead & 0x1FU;
            lowest = 0x80U;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length = 3;
            code = lead & 0x0FU;
            lowest = 0x800U;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length = 4;
            code = lead & 0x07U;
            lowest = 0x10000U;
        }

        bool valid = length != 0 && length <= raw.size() - at;
        for (std::size_t k = 1; valid && k < length; ++k) {
            const std::uint32_t next = byte(at + k);
            valid = (next & 0xC0U) == 0x80U;
            code = (code << 6U) | (next & 0x3FU);
        }
        // An overlong form, a surrogate and anything past the last code point
        // are all refused by a strict reader further on.
        valid = valid && code >= lowest && code <= 0x10FFFFU
                && !(code >= 0xD800U && code <= 0xDFFFU);
        if (!valid) {
            ++at;
            continue;
        }

        if (code < 0x20U || (code >= 0x7FU && code <= 0x9FU)) {
            out += ' ';
        } else {
            out.append(raw.substr(at, length));
        }
        at += length;
    }
    return out;
}

// std::format's own shortest form turns 1000000.0 into 1e+06, which is not how
// anybody reads a sample rate.
[[nodiscard]] std::string number_text(double value)
{
    return value == std::floor(value) ? std::format("{:.0f}", value)
                                      : std::format("{:.1f}", value);
}

#ifdef _WIN32

[[nodiscard]] std::vector<std::string> split_modes(std::string_view text)
{
    std::vector<std::string> modes;
    while (!text.empty()) {
        const std::size_t space = text.find(' ');
        const std::string_view word = text.substr(0, space);
        if (!word.empty()) {
            modes.emplace_back(word);
        }
        if (space == std::string_view::npos) {
            break;
        }
        text.remove_prefix(space + 1);
    }
    return modes;
}

// What is wrong with a descriptor, naming the field, or empty. The comparisons
// are written so that a NaN fails them, but the finite checks come first so
// the sentence says what is actually wrong.
[[nodiscard]] std::string descriptor_complaint(const rv_signal_decoder_desc& desc,
                                               const SignalDecoderInfo& info)
{
    if (desc.struct_size != sizeof(rv_signal_decoder_desc)) {
        return std::format("struct_size came back as {} and this build uses {}",
                           desc.struct_size,
                           sizeof(rv_signal_decoder_desc));
    }
    if (desc.output_sample_rate < 8000U || desc.output_sample_rate > 192000U) {
        return std::format("output_sample_rate is {} and must be from 8000 to 192000",
                           desc.output_sample_rate);
    }
    if (desc.output_channels != 1U && desc.output_channels != 2U) {
        return std::format("output_channels is {} and must be 1 or 2", desc.output_channels);
    }
    if (desc.reserved0 != 0U) {
        return std::format("reserved0 is {} and must be 0", desc.reserved0);
    }

    const std::pair<const char*, double> numbers[] = {
        {"bandwidth_hz", desc.bandwidth_hz},
        {"min_sample_rate", desc.min_sample_rate},
        {"preferred_sample_rate", desc.preferred_sample_rate},
        {"max_sample_rate", desc.max_sample_rate},
    };
    for (const auto& [field, value] : numbers) {
        if (!std::isfinite(value)) {
            return std::format("{} is not a finite number", field);
        }
    }

    if (!(desc.bandwidth_hz > 0.0)) {
        return std::format("bandwidth_hz is {} and must be above 0", desc.bandwidth_hz);
    }
    if (!(desc.min_sample_rate > desc.bandwidth_hz)) {
        return std::format("min_sample_rate is {} and must be above bandwidth_hz, which is {}",
                           number_text(desc.min_sample_rate),
                           number_text(desc.bandwidth_hz));
    }
    if (!(desc.max_sample_rate >= desc.min_sample_rate)) {
        return std::format("max_sample_rate is {} and is below min_sample_rate, which is {}",
                           number_text(desc.max_sample_rate),
                           number_text(desc.min_sample_rate));
    }
    if (!(desc.preferred_sample_rate >= desc.min_sample_rate
          && desc.preferred_sample_rate <= desc.max_sample_rate)) {
        return std::format("preferred_sample_rate is {} and must be from {} to {}",
                           number_text(desc.preferred_sample_rate),
                           number_text(desc.min_sample_rate),
                           number_text(desc.max_sample_rate));
    }
    if (info.name.empty()) {
        return "name is empty";
    }
    return {};
}

[[nodiscard]] SignalDecoderInfo info_from_desc(const rv_signal_decoder_desc& desc)
{
    SignalDecoderInfo info;
    info.name = clean_text(desc.name, sizeof desc.name);
    info.version = clean_text(desc.version, sizeof desc.version);
    info.output_rate = desc.output_sample_rate;
    info.output_channels = desc.output_channels;
    info.bandwidth_hz = desc.bandwidth_hz;
    info.min_rate = desc.min_sample_rate;
    info.preferred_rate = desc.preferred_sample_rate;
    info.max_rate = desc.max_sample_rate;
    info.modes = split_modes(clean_text(desc.modes, sizeof desc.modes));
    return info;
}

// One entry point, by name, so a missing symbol can be reported as the name.
struct EntryPoint {
    const char* name;
    void** slot;
};

[[nodiscard]] long long last_os_error() noexcept
{
    return static_cast<long long>(GetLastError());
}

[[nodiscard]] SignalDecoderReport load_one(const std::filesystem::path& path,
                                           std::shared_ptr<SignalDecoderModule>& out_module)
{
    SignalDecoderReport report;
    report.path = path;
    const std::string file = path.filename().string();

    // The flags are core/decode/vocoder_plugin.cpp's, for its reason: a
    // plugin's own dependencies resolve from the plugin's directory and the
    // system's, never from the working directory. They need the absolute path
    // the caller made.
    const HMODULE handle = LoadLibraryExW(path.c_str(),
                                          nullptr,
                                          LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
                                              | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (handle == nullptr) {
        report.refusal = PluginRefusal::LoadFailed;
        report.os_error = last_os_error();
        report.detail = std::format(
            "{} did not load: Windows error {}, {}. The usual cause is a dependency of the "
            "plugin that is not beside it; put its DLLs in the same directory",
            file,
            report.os_error,
            plugin::os_error_text(report.os_error));
        return report;
    }

    auto module = std::make_shared<SignalDecoderModule>();
    module->path = path;
    module->handle = handle;

    rv_signal_decoder_abi_version_fn version_fn = nullptr;

    // Function pointer to object pointer is conditionally supported by the
    // standard and guaranteed by Win32, which is all this branch is built for.
    const EntryPoint entries[] = {
        {"revenant_signal_decoder_abi_version", reinterpret_cast<void**>(&version_fn)},
        {"revenant_signal_decoder_describe", reinterpret_cast<void**>(&module->describe)},
        {"revenant_signal_decoder_create", reinterpret_cast<void**>(&module->create)},
        {"revenant_signal_decoder_process", reinterpret_cast<void**>(&module->process)},
        {"revenant_signal_decoder_read_audio", reinterpret_cast<void**>(&module->read_audio)},
        {"revenant_signal_decoder_get_status", reinterpret_cast<void**>(&module->get_status)},
        {"revenant_signal_decoder_get_program", reinterpret_cast<void**>(&module->get_program)},
        {"revenant_signal_decoder_select_program",
         reinterpret_cast<void**>(&module->select_program)},
        {"revenant_signal_decoder_get_text", reinterpret_cast<void**>(&module->get_text)},
        {"revenant_signal_decoder_destroy", reinterpret_cast<void**>(&module->destroy)},
    };

    for (const EntryPoint& entry : entries) {
        FARPROC symbol = GetProcAddress(handle, entry.name);
        if (symbol == nullptr) {
            report.refusal = PluginRefusal::MissingEntryPoint;
            report.os_error = last_os_error();
            report.detail = std::format(
                "{} does not export {}, so it is not a signal decoder plugin of ABI version {}; a "
                "plugin must export all {} entry points in core/decode/signal_decoder_abi.h",
                file,
                entry.name,
                RV_SIGNAL_DECODER_ABI_VERSION,
                std::size(entries));
            return report;
        }
        *entry.slot = reinterpret_cast<void*>(symbol);
    }

    report.abi_version = version_fn();
    if (report.abi_version != RV_SIGNAL_DECODER_ABI_VERSION) {
        report.refusal = PluginRefusal::AbiVersionMismatch;
        report.detail = std::format(
            "{} reports signal decoder ABI version {} and this build speaks {}, so it was not "
            "loaded; rebuild the plugin against core/decode/signal_decoder_abi.h from this "
            "version of Revenant",
            file,
            report.abi_version,
            RV_SIGNAL_DECODER_ABI_VERSION);
        return report;
    }

    rv_signal_decoder_desc desc{};
    desc.struct_size = static_cast<std::uint32_t>(sizeof(rv_signal_decoder_desc));
    const std::int32_t code = module->describe(&desc);
    if (code != RV_SIGNAL_DECODER_OK) {
        report.refusal = PluginRefusal::DescriptorRejected;
        report.detail = std::format(
            "{} returned {} from describe: {}. This build passes a {}-byte "
            "rv_signal_decoder_desc; a plugin built against an edited copy of the header will "
            "refuse it even when the ABI version matches",
            file,
            code,
            abi_status_text(code),
            sizeof(rv_signal_decoder_desc));
        return report;
    }

    module->info = info_from_desc(desc);
    if (const std::string complaint = descriptor_complaint(desc, module->info);
        !complaint.empty()) {
        report.refusal = PluginRefusal::DescriptorRejected;
        report.detail = std::format(
            "{} described itself in a way this build cannot use: {}. The plugin needs correcting "
            "by its author",
            file,
            complaint);
        return report;
    }

    if (module->info.modes.empty()) {
        report.refusal = PluginRefusal::OffersNothing;
        report.detail = std::format(
            "{} loaded and its modes field names no receiver mode, so there is nothing to turn it "
            "on for; check the plugin's configuration",
            file);
        return report;
    }

    std::string modes;
    for (const std::string& mode : module->info.modes) {
        if (!modes.empty()) {
            modes += ' ';
        }
        modes += mode;
    }

    report.loaded = true;
    report.info = module->info;
    report.detail = std::format("{} loaded, ABI {}, offering {} for {}",
                                file,
                                report.abi_version,
                                module->info.name,
                                modes);

    out_module = std::move(module);
    return report;
}

#endif  // _WIN32

}  // namespace

// ---------------------------------------------------------------------------
// SignalDecoderInfo and the rate
// ---------------------------------------------------------------------------

bool SignalDecoderInfo::serves(std::string_view mode) const noexcept
{
    return std::find(modes.begin(), modes.end(), mode) != modes.end();
}

Expected<SignalDecoderRate> choose_signal_decoder_rate(const SignalDecoderInfo& info,
                                                       std::int64_t source_rate)
{
    if (source_rate <= 0) {
        return fail(std::format("{} needs an open source with a known sample rate", info.name));
    }

    const double source = static_cast<double>(source_rate);

    // The tap does not decimate below one sample a second, so the source rate
    // bounds the search whatever the plugin declared.
    const auto last = static_cast<std::uint32_t>(std::min<std::int64_t>(
        source_rate, std::numeric_limits<std::uint32_t>::max() - 1U));

    std::uint32_t chosen = 0;
    for (std::uint32_t decimation = 1; decimation <= last; ++decimation) {
        const double rate = source / static_cast<double>(decimation);
        const bool below = !(rate >= info.preferred_rate);
        if (below && chosen != 0) {
            break;
        }
        const double usable = decimation == 1 ? rate : kWidebandTapFlatFraction * rate;
        const bool fits = rate >= info.min_rate && rate <= info.max_rate
                          && info.bandwidth_hz <= usable;
        if (fits) {
            chosen = decimation;
        }
        // The first rate under the preferred one is the best of those: the
        // rest are lower still and carry less.
        if (below) {
            break;
        }
    }

    if (chosen == 0) {
        const std::string needs = std::format(
            "{} needs from {} to {} samples a second with {} Hz of clean spectrum",
            info.name,
            number_text(info.min_rate),
            number_text(info.max_rate),
            number_text(info.bandwidth_hz));
        if (source < info.min_rate) {
            return fail(std::format(
                "{}, and the source delivers {}, which is too slow. Set the source to {} or more",
                needs,
                source_rate,
                number_text(std::ceil(info.min_rate))));
        }
        return fail(std::format(
            "{}, and no whole division of the source's {} gives that. Set the source to a rate "
            "that is a whole multiple of one from {} to {}",
            needs,
            source_rate,
            number_text(
                std::ceil(std::max(info.min_rate, info.bandwidth_hz / kWidebandTapFlatFraction))),
            number_text(info.max_rate)));
    }

    const auto numerator = static_cast<std::uint64_t>(source_rate);
    const std::uint64_t common = std::gcd(numerator, static_cast<std::uint64_t>(chosen));
    SignalDecoderRate out;
    out.decimation = chosen;
    out.numerator = numerator / common;
    out.denominator = chosen / common;
    return out;
}

// ---------------------------------------------------------------------------
// SignalDecoder
// ---------------------------------------------------------------------------

SignalDecoder::SignalDecoder(std::shared_ptr<SignalDecoderModule> module, SignalDecoderInfo info,
                             void* handle, std::uint32_t max_block_frames)
    : module_(std::move(module)),
      info_(std::move(info)),
      handle_(handle),
      max_block_frames_(max_block_frames)
{
}

SignalDecoder::~SignalDecoder()
{
    if (handle_ != nullptr) {
        module_->destroy(static_cast<rv_signal_decoder*>(handle_));
    }
}

Status SignalDecoder::broken(std::string sentence)
{
    poison_ = std::move(sentence);
    return fail(poison_);
}

Status SignalDecoder::check(std::int32_t code, std::string_view call)
{
    if (code >= 0) {
        return {};
    }
    return broken(std::format("{} from {} returned {} from {}: {}",
                              info_.name,
                              module_->path.filename().string(),
                              code,
                              call,
                              abi_status_text(code)));
}

Status SignalDecoder::process(const SignalDecoderBlock& block)
{
    if (!poison_.empty()) {
        return fail(poison_);
    }
    if (block.iq.size() % 2 != 0) {
        return broken(std::format("{} was about to be given half a sample, which is a fault in "
                                  "Revenant and not in the plugin",
                                  info_.name));
    }

    held_gap_ = held_gap_ || block.gap;
    held_retune_ = held_retune_ || block.retune;
    if (block.gap) {
        held_lost_ += block.frames_lost;
    }

    std::span<const float> left = block.iq;
    std::uint64_t first = block.first_frame;
    while (!left.empty()) {
        const auto frames = static_cast<std::uint32_t>(
            std::min<std::size_t>(left.size() / 2, max_block_frames_));

        rv_signal_decoder_block out{};
        out.struct_size = static_cast<std::uint32_t>(sizeof(rv_signal_decoder_block));
        out.flags = (held_gap_ ? RV_SIGNAL_DECODER_BLOCK_GAP : 0U)
                    | (held_retune_ ? RV_SIGNAL_DECODER_BLOCK_RETUNE : 0U);
        out.frame_count = frames;
        out.iq = left.data();
        out.first_frame = first;
        out.frames_lost = held_lost_;
        out.center_hz = block.center_hz;

        // Only the first piece of a split block follows the gap or the retune.
        held_gap_ = false;
        held_retune_ = false;
        held_lost_ = 0;

        const std::int32_t code =
            module_->process(static_cast<rv_signal_decoder*>(handle_), &out);
        if (Status checked = check(code, "process"); !checked) {
            return checked;
        }
        left = left.subspan(static_cast<std::size_t>(frames) * 2);
        first += frames;
    }
    return {};
}

Status SignalDecoder::read_audio(std::vector<float>& out)
{
    if (!poison_.empty()) {
        return fail(poison_);
    }

    const std::size_t channels = info_.output_channels;
    const std::uint64_t limit = kMaxReadSeconds * info_.output_rate;
    std::uint64_t total = 0;
    for (;;) {
        const std::size_t base = out.size();
        out.resize(base + kReadFrames * channels);

        std::uint32_t written = 0;
        const std::int32_t code = module_->read_audio(static_cast<rv_signal_decoder*>(handle_),
                                                      out.data() + base,
                                                      kReadFrames,
                                                      &written);
        if (Status checked = check(code, "read_audio"); !checked) {
            out.resize(base);
            return checked;
        }
        if (written > kReadFrames) {
            out.resize(base);
            return broken(std::format(
                "{} from {} reported writing {} audio frames into a buffer of {} and is not being "
                "called again; the plugin does not honour capacity_frames, so replace it or "
                "report it to its author",
                info_.name,
                module_->path.filename().string(),
                written,
                kReadFrames));
        }

        out.resize(base + written * channels);
        for (std::size_t k = base; k < out.size(); ++k) {
            out[k] = std::isfinite(out[k]) ? std::clamp(out[k], -1.0F, 1.0F) : 0.0F;
        }

        total += written;
        if (total > limit) {
            return broken(std::format(
                "{} from {} handed over more than {} seconds of audio at once without running "
                "dry and is not being called again; report it to the plugin's author",
                info_.name,
                module_->path.filename().string(),
                kMaxReadSeconds));
        }
        if (written < kReadFrames) {
            return {};
        }
    }
}

Expected<SignalDecoderState> SignalDecoder::state()
{
    if (!poison_.empty()) {
        return fail(poison_);
    }

    rv_signal_decoder_status status{};
    status.struct_size = static_cast<std::uint32_t>(sizeof(rv_signal_decoder_status));
    const std::int32_t code =
        module_->get_status(static_cast<rv_signal_decoder*>(handle_), &status);
    if (Status checked = check(code, "get_status"); !checked) {
        return std::unexpected(checked.error());
    }

    SignalDecoderState out;
    out.locked = (status.flags & RV_SIGNAL_DECODER_STATUS_LOCKED) != 0U;
    out.audio = (status.flags & RV_SIGNAL_DECODER_STATUS_AUDIO) != 0U;
    if (std::isfinite(status.quality) && status.quality >= 0.0F) {
        out.quality = std::min(status.quality, 1.0F);
    }
    if (status.current_program != RV_SIGNAL_DECODER_NO_PROGRAM) {
        out.program = status.current_program;
    }
    out.program_revision = status.program_revision;
    out.text_revision = status.text_revision;
    return out;
}

Expected<std::vector<SignalDecoderProgram>> SignalDecoder::programs()
{
    if (!poison_.empty()) {
        return fail(poison_);
    }

    std::vector<SignalDecoderProgram> out;
    for (std::uint32_t index = 0; index < RV_SIGNAL_DECODER_MAX_PROGRAMS; ++index) {
        rv_signal_decoder_program program{};
        program.struct_size = static_cast<std::uint32_t>(sizeof(rv_signal_decoder_program));
        const std::int32_t code =
            module_->get_program(static_cast<rv_signal_decoder*>(handle_), index, &program);
        if (Status checked = check(code, "get_program"); !checked) {
            return std::unexpected(checked.error());
        }
        if (code != RV_SIGNAL_DECODER_OK) {
            break;
        }

        // An id is what a person's choice is sent back as, so an entry that
        // cannot be told from another, or from no choice, cannot be offered.
        const bool taken = std::any_of(out.begin(), out.end(), [&program](const auto& have) {
            return have.id == program.id;
        });
        if (taken || program.id == RV_SIGNAL_DECODER_NO_PROGRAM) {
            continue;
        }
        out.push_back(
            SignalDecoderProgram{program.id, clean_text(program.name, sizeof program.name)});
    }
    return out;
}

Expected<SignalDecoderText> SignalDecoder::text()
{
    if (!poison_.empty()) {
        return fail(poison_);
    }

    SignalDecoderText out;
    const std::pair<std::uint32_t, std::string*> keys[] = {
        {RV_SIGNAL_DECODER_TEXT_STATION, &out.station},
        {RV_SIGNAL_DECODER_TEXT_SLOGAN, &out.slogan},
        {RV_SIGNAL_DECODER_TEXT_TITLE, &out.title},
        {RV_SIGNAL_DECODER_TEXT_ARTIST, &out.artist},
        {RV_SIGNAL_DECODER_TEXT_ALBUM, &out.album},
        {RV_SIGNAL_DECODER_TEXT_GENRE, &out.genre},
        {RV_SIGNAL_DECODER_TEXT_MESSAGE, &out.message},
        {RV_SIGNAL_DECODER_TEXT_STATUS, &out.status},
    };
    for (const auto& [key, slot] : keys) {
        std::array<char, kTextCapacity> buffer{};
        const std::int32_t code = module_->get_text(static_cast<rv_signal_decoder*>(handle_),
                                                    key,
                                                    buffer.data(),
                                                    static_cast<std::uint32_t>(buffer.size()));
        if (code == RV_SIGNAL_DECODER_ERR_UNSUPPORTED) {
            continue;
        }
        if (Status checked = check(code, "get_text"); !checked) {
            return std::unexpected(checked.error());
        }
        if (code == RV_SIGNAL_DECODER_OK) {
            *slot = clean_text(buffer.data(), buffer.size());
        }
    }
    return out;
}

Expected<bool> SignalDecoder::select_program(std::uint32_t id)
{
    if (!poison_.empty()) {
        return fail(poison_);
    }
    if (id == RV_SIGNAL_DECODER_NO_PROGRAM) {
        return false;
    }

    const std::int32_t code =
        module_->select_program(static_cast<rv_signal_decoder*>(handle_), id);
    if (code == RV_SIGNAL_DECODER_ERR_NO_PROGRAM) {
        return false;
    }
    if (Status checked = check(code, "select_program"); !checked) {
        return std::unexpected(checked.error());
    }
    return true;
}

// ---------------------------------------------------------------------------
// SignalDecoderSet
// ---------------------------------------------------------------------------

SignalDecoderSet::~SignalDecoderSet() = default;
SignalDecoderSet::SignalDecoderSet(SignalDecoderSet&&) noexcept = default;
SignalDecoderSet& SignalDecoderSet::operator=(SignalDecoderSet&&) noexcept = default;

std::string SignalDecoderSet::status_line() const
{
    const std::string where = directory_.empty() ? std::string("<unknown>") : directory_.string();

    // First, because on a platform that cannot load a plugin the one report
    // says so and the folder's absence would be a misleading reason.
    if (modules_.empty() && !reports_.empty()) {
        std::string refusals;
        for (const SignalDecoderReport& report : reports_) {
            if (!refusals.empty()) {
                refusals += "; ";
            }
            refusals += report.detail;
        }
        return std::format("no signal decoder: {} file(s) in {}, none usable. {}",
                           reports_.size(),
                           where,
                           refusals);
    }

    if (!directory_present_) {
        return std::format(
            "no signal decoder: {} does not exist, so no plugin was scanned. Create it beside the "
            "executable and put a signal decoder plugin DLL in it. Receivers and their own audio "
            "are unaffected",
            where);
    }

    if (reports_.empty()) {
        return std::format(
            "no signal decoder: {} exists and holds no .dll. Receivers and their own audio are "
            "unaffected",
            where);
    }

    std::string loaded;
    for (const SignalDecoderReport& report : reports_) {
        if (!report.loaded || !report.info) {
            continue;
        }
        if (!loaded.empty()) {
            loaded += "; ";
        }
        loaded += report.info->name;
        if (!report.info->version.empty()) {
            loaded += std::format(" {}", report.info->version);
        }
        loaded += std::format(" from {}", report.path.filename().string());
    }

    std::string line =
        std::format("{} signal decoder(s) from {}: {}", modules_.size(), where, loaded);
    if (const std::size_t refused = reports_.size() - modules_.size(); refused != 0) {
        line += std::format(". {} file(s) in the same directory were refused", refused);
    }
    return line;
}

const SignalDecoderInfo* SignalDecoderSet::find(std::string_view name,
                                                std::string_view mode) const
{
    for (const std::shared_ptr<SignalDecoderModule>& module : modules_) {
        const SignalDecoderInfo& info = module->info;
        if (name.empty()) {
            if (info.serves(mode)) {
                return &info;
            }
        } else if (info.name == name) {
            // The first of a name is the one open() opens, so a later file of
            // the same name must not answer for it.
            return info.serves(mode) ? &info : nullptr;
        }
    }
    return nullptr;
}

Expected<std::unique_ptr<SignalDecoder>> SignalDecoderSet::open(
    std::string_view name, const SignalDecoderRate& rate, std::int64_t center_hz,
    std::uint32_t max_block_frames) const
{
    if (rate.numerator == 0 || rate.denominator == 0 || max_block_frames == 0) {
        return fail(std::format(
            "a signal decoder needs a sample rate and a block size, and {} was given {}/{} and {}",
            name,
            rate.numerator,
            rate.denominator,
            max_block_frames));
    }

    for (const std::shared_ptr<SignalDecoderModule>& module : modules_) {
        if (module->info.name != name) {
            continue;
        }

        rv_signal_decoder_config config{};
        config.struct_size = static_cast<std::uint32_t>(sizeof(rv_signal_decoder_config));
        config.max_block_frames = max_block_frames;
        config.rate_numerator = rate.numerator;
        config.rate_denominator = rate.denominator;
        config.center_hz = center_hz;

        rv_signal_decoder* const handle = module->create(&config);
        if (handle == nullptr) {
            return fail(std::format(
                "{} from {} declined to open at {} samples a second and gave no reason; the "
                "receiver keeps its own audio. Check the plugin's own requirements and whether "
                "it is already in use",
                module->info.name,
                module->path.filename().string(),
                number_text(rate.hz())));
        }
        return std::unique_ptr<SignalDecoder>(
            new SignalDecoder(module, module->info, handle, max_block_frames));
    }

    std::string available;
    for (const std::shared_ptr<SignalDecoderModule>& module : modules_) {
        if (!available.empty()) {
            available += "; ";
        }
        available += module->info.name;
    }
    return fail(std::format("no loaded signal decoder is called {}. {} currently offers {}",
                            name,
                            directory_.empty() ? std::string("<unknown>") : directory_.string(),
                            available.empty() ? std::string("nothing") : available));
}

std::filesystem::path default_signal_decoder_directory()
{
    return plugin::directory_beside_executable(kSignalDecoderDirectoryName);
}

SignalDecoderSet scan_signal_decoders(const SignalDecoderScanOptions& options)
{
    SignalDecoderSet set;
    set.directory_ = options.directory.value_or(default_signal_decoder_directory());

#ifndef _WIN32
    // Reported rather than left empty, so it cannot be taken for a machine
    // with no plugins installed.
    SignalDecoderReport unsupported;
    unsupported.path = set.directory_;
    unsupported.refusal = PluginRefusal::NotSupportedOnThisPlatform;
    unsupported.detail =
        "signal decoder plugins are loaded with LoadLibrary and this build is not for Windows; "
        "the dlopen path is not written yet, so no plugin can be loaded here";
    set.reports_.push_back(std::move(unsupported));
    return set;
#else
    std::error_code ec;
    if (set.directory_.empty() || !std::filesystem::is_directory(set.directory_, ec)) {
        return set;
    }

    // Absolute because LoadLibraryExW's search flags require it, and because a
    // relative directory would otherwise move with the working directory.
    const std::filesystem::path root = std::filesystem::absolute(set.directory_, ec);
    if (ec) {
        return set;
    }
    set.directory_ = root;
    set.directory_present_ = true;

    for (const std::filesystem::path& candidate : plugin::dll_candidates(root)) {
        std::shared_ptr<SignalDecoderModule> module;
        SignalDecoderReport report = load_one(candidate, module);
        if (module) {
            set.modules_.push_back(std::move(module));
        }
        set.reports_.push_back(std::move(report));
    }
    return set;
#endif
}

}  // namespace revenant::decode
