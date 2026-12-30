// The signal decoder plugin loader, the choice of rate, and one decoder driven
// by hand, against real DLLs. tests/plugin/signal_decoder_test_plugin.cpp is
// the fixture and says what each build of it does.
//
// The fixture checks the host as well: a call on the wrong thread or a block
// that does not follow the last makes its process fail, so a case here that
// goes on processing without a failure has also shown that those were right.

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "core/decode/signal_decoder_abi.h"
#include "core/decode/signal_decoder_plugin.h"
#include "tests/support/temp_path.h"

#include "signal_decoder_test_plugin_paths.h"

using revenant::Status;
using revenant::decode::choose_signal_decoder_rate;
using revenant::decode::PluginRefusal;
using revenant::decode::scan_signal_decoders;
using revenant::decode::SignalDecoder;
using revenant::decode::SignalDecoderBlock;
using revenant::decode::SignalDecoderInfo;
using revenant::decode::SignalDecoderRate;
using revenant::decode::SignalDecoderReport;
using revenant::decode::SignalDecoderScanOptions;
using revenant::decode::SignalDecoderSet;

namespace {

constexpr const char* kName = "test-signal";
constexpr std::int64_t kSourceRate = 2'400'000;
constexpr std::int64_t kCenterHz = 97'100'000;
constexpr std::uint32_t kMaxBlock = 4'096;

// 50 ms at 800000/3 samples a second is 13333.3 frames, so the fourth full
// block is the one that locks.
constexpr std::uint64_t kBlocksToLock = 4;

// A power of 0.01, well above the fixture's threshold of 1e-4.
constexpr float kCarrier = 0.1F;

// One directory per case, emptied first, for the reason
// tests/decode/test_vocoder_plugin.cpp's case_directory gives.
[[nodiscard]] std::filesystem::path case_directory(const std::string& name)
{
    std::error_code ec;
    const std::filesystem::path dir =
        revenant::test::unique_temp_path("revenant_signal_decoder_tests-" + name);
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    return dir;
}

void install(const std::filesystem::path& dir, const char* built_dll)
{
    const std::filesystem::path source(built_dll);
    REQUIRE(std::filesystem::exists(source));
    std::error_code ec;
    std::filesystem::copy_file(source, dir / source.filename(),
                               std::filesystem::copy_options::overwrite_existing, ec);
    REQUIRE_FALSE(ec);
}

[[nodiscard]] SignalDecoderSet scan(const std::filesystem::path& dir)
{
    SignalDecoderScanOptions options;
    options.directory = dir;
    return scan_signal_decoders(options);
}

[[nodiscard]] SignalDecoderSet scan_one(const std::string& name, const char* built_dll)
{
    const std::filesystem::path dir = case_directory(name);
    install(dir, built_dll);
    return scan(dir);
}

[[nodiscard]] bool contains(std::string_view haystack, std::string_view needle)
{
    return haystack.find(needle) != std::string_view::npos;
}

[[nodiscard]] std::string file_name(const char* built_dll)
{
    return std::filesystem::path(built_dll).filename().string();
}

// One file, refused for one reason, in a sentence that names it.
void require_refused(const SignalDecoderSet& set, PluginRefusal refusal,
                     const std::string& file)
{
    INFO(set.status_line());
    REQUIRE(set.directory_present());
    REQUIRE(set.empty());
    REQUIRE(set.reports().size() == 1);
    const SignalDecoderReport& report = set.reports()[0];
    INFO(report.detail);
    REQUIRE_FALSE(report.loaded);
    REQUIRE(report.refusal == refusal);
    REQUIRE_FALSE(report.info.has_value());
    REQUIRE(contains(report.detail, file));
    REQUIRE_FALSE(set.status_line().empty());
    REQUIRE(set.find("", "wfm") == nullptr);
}

[[nodiscard]] SignalDecoderInfo wants(double bandwidth, double min, double preferred, double max)
{
    SignalDecoderInfo info;
    info.name = "rate-case";
    info.version = "1";
    info.output_rate = 44'100;
    info.output_channels = 2;
    info.bandwidth_hz = bandwidth;
    info.min_rate = min;
    info.preferred_rate = preferred;
    info.max_rate = max;
    info.modes = {"wfm"};
    return info;
}

void require_rate(const SignalDecoderInfo& info, std::int64_t source, std::uint32_t decimation,
                  std::uint64_t numerator, std::uint64_t denominator)
{
    INFO("source " << source);
    const auto rate = choose_signal_decoder_rate(info, source);
    REQUIRE(rate.has_value());
    REQUIRE(rate->decimation == decimation);
    REQUIRE(rate->numerator == numerator);
    REQUIRE(rate->denominator == denominator);
}

[[nodiscard]] SignalDecoderRate fixture_rate()
{
    SignalDecoderRate rate;
    rate.decimation = 9;
    rate.numerator = 800'000;
    rate.denominator = 3;
    return rate;
}

[[nodiscard]] std::unique_ptr<SignalDecoder> open_fixture(const SignalDecoderSet& set)
{
    INFO(set.status_line());
    auto opened = set.open(kName, fixture_rate(), kCenterHz, kMaxBlock);
    INFO((opened.has_value() ? std::string("opened") : opened.error().message));
    REQUIRE(opened.has_value());
    REQUIRE(*opened != nullptr);
    return std::move(*opened);
}

// Feeds a decoder as the engine would, keeping the frame count.
class Feed {
public:
    explicit Feed(SignalDecoder& decoder) : decoder_(decoder) {}

    [[nodiscard]] Status send(float amplitude, std::size_t frames = kMaxBlock)
    {
        return send_block(amplitude, frames, SignalDecoderBlock{});
    }

    [[nodiscard]] Status gap(float amplitude, std::uint64_t lost, std::size_t frames = kMaxBlock)
    {
        SignalDecoderBlock block;
        block.gap = true;
        block.frames_lost = lost;
        return send_block(amplitude, frames, block);
    }

    [[nodiscard]] Status retune(float amplitude, std::int64_t center_hz)
    {
        center_hz_ = center_hz;
        SignalDecoderBlock block;
        block.retune = true;
        return send_block(amplitude, kMaxBlock, block);
    }

    // Loses frames without saying so, which no host may do.
    void skip(std::uint64_t frames) { next_frame_ += frames; }

    void lock()
    {
        for (std::uint64_t i = 0; i < kBlocksToLock; ++i) {
            REQUIRE(send(kCarrier).has_value());
        }
        const auto state = decoder_.state();
        REQUIRE(state.has_value());
        REQUIRE(state->locked);
    }

private:
    [[nodiscard]] Status send_block(float amplitude, std::size_t frames, SignalDecoderBlock block)
    {
        std::vector<float> iq(frames * 2, 0.0F);
        for (std::size_t i = 0; i < iq.size(); i += 2) {
            iq[i] = amplitude;
        }
        block.iq = iq;
        block.first_frame = next_frame_ + block.frames_lost;
        block.center_hz = center_hz_;
        next_frame_ = block.first_frame + frames;
        return decoder_.process(block);
    }

    SignalDecoder& decoder_;
    std::uint64_t next_frame_ = 0;
    std::int64_t center_hz_ = kCenterHz;
};

[[nodiscard]] std::size_t rising_crossings(const std::vector<float>& stereo)
{
    std::size_t count = 0;
    for (std::size_t i = 2; i < stereo.size(); i += 2) {
        if (stereo[i - 2] < 0.0F && stereo[i] >= 0.0F) {
            ++count;
        }
    }
    return count;
}

// Structure only: lead bytes, continuation bytes, and the overlong,
// surrogate and past-the-end ranges.
[[nodiscard]] bool valid_utf8(std::string_view text)
{
    std::size_t i = 0;
    while (i < text.size()) {
        const auto lead = static_cast<unsigned char>(text[i]);
        std::size_t length = 0;
        std::uint32_t value = 0;
        if (lead < 0x80) {
            ++i;
            continue;
        }
        if (lead >= 0xC2 && lead <= 0xDF) {
            length = 2;
            value = lead & 0x1FU;
        } else if (lead >= 0xE0 && lead <= 0xEF) {
            length = 3;
            value = lead & 0x0FU;
        } else if (lead >= 0xF0 && lead <= 0xF4) {
            length = 4;
            value = lead & 0x07U;
        } else {
            return false;
        }
        if (i + length > text.size()) {
            return false;
        }
        for (std::size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            value = (value << 6U) | (next & 0x3FU);
        }
        if ((length == 3 && value < 0x800) || (length == 4 && value < 0x10000) ||
            (value >= 0xD800 && value <= 0xDFFF) || value > 0x10FFFF) {
            return false;
        }
        i += length;
    }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------
// The directory
// ---------------------------------------------------------------------------

TEST_CASE("The default signal decoder plugin directory sits beside the executable", "[plugin]")
{
    const std::filesystem::path dir = revenant::decode::default_signal_decoder_directory();
    REQUIRE(dir.is_absolute());
    REQUIRE(dir.filename() == "signal-decoders");
}

TEST_CASE("A missing signal decoder plugin directory is reported and is not an error", "[plugin]")
{
    const std::filesystem::path dir = case_directory("absent") / "not-created";
    const SignalDecoderSet set = scan(dir);

    REQUIRE_FALSE(set.directory_present());
    REQUIRE(set.empty());
    REQUIRE(set.reports().empty());
    REQUIRE(set.directory() == dir);
    REQUIRE(contains(set.status_line(), dir.string()));
    REQUIRE(set.find("", "wfm") == nullptr);

    const auto opened = set.open(kName, fixture_rate(), kCenterHz, kMaxBlock);
    REQUIRE_FALSE(opened.has_value());
    REQUIRE(contains(opened.error().message, kName));
}

TEST_CASE("An empty signal decoder plugin directory reads differently from a missing one",
          "[plugin]")
{
    const std::filesystem::path dir = case_directory("empty");
    const SignalDecoderSet present = scan(dir);
    const SignalDecoderSet absent = scan(dir / "not-created");

    REQUIRE(present.directory_present());
    REQUIRE(present.empty());
    REQUIRE(present.reports().empty());
    REQUIRE_FALSE(present.status_line().empty());

    // The paths differ, so they are taken out before the sentences are
    // compared.
    std::string with_dir = present.status_line();
    std::string without_dir = absent.status_line();
    const std::string absent_path = (dir / "not-created").string();
    if (const auto at = with_dir.find(dir.string()); at != std::string::npos) {
        with_dir.erase(at, dir.string().size());
    }
    if (const auto at = without_dir.find(absent_path); at != std::string::npos) {
        without_dir.erase(at, absent_path.size());
    }
    REQUIRE(with_dir != without_dir);
}

// ---------------------------------------------------------------------------
// Refusals
// ---------------------------------------------------------------------------

TEST_CASE("A file that is not a DLL is refused as a signal decoder plugin", "[plugin]")
{
    const std::filesystem::path dir = case_directory("not-a-dll");
    {
        std::ofstream file(dir / "notes.dll", std::ios::binary);
        file << "this is not an executable image";
        REQUIRE(file.good());
    }
    const SignalDecoderSet set = scan(dir);
    require_refused(set, PluginRefusal::LoadFailed, "notes.dll");
    REQUIRE(set.reports()[0].os_error != 0);
}

TEST_CASE("A signal decoder plugin without every export is refused by the missing name",
          "[plugin]")
{
    const SignalDecoderSet set = scan_one("nosym", kTestSignalDecoderNoSymbol);
    require_refused(set, PluginRefusal::MissingEntryPoint, file_name(kTestSignalDecoderNoSymbol));
    REQUIRE(contains(set.reports()[0].detail, "revenant_signal_decoder_get_text"));
}

TEST_CASE("A signal decoder plugin built for another ABI version is refused", "[plugin]")
{
    const SignalDecoderSet set = scan_one("oldabi", kTestSignalDecoderOldAbi);
    require_refused(set, PluginRefusal::AbiVersionMismatch, file_name(kTestSignalDecoderOldAbi));
    REQUIRE(set.reports()[0].abi_version == 0);
}

TEST_CASE("A signal decoder plugin that cannot describe itself is refused", "[plugin]")
{
    const SignalDecoderSet set = scan_one("baddescribe", kTestSignalDecoderBadDescribe);
    require_refused(set, PluginRefusal::DescriptorRejected,
                    file_name(kTestSignalDecoderBadDescribe));
}

TEST_CASE("A signal decoder plugin with a bandwidth that is not a number is refused", "[plugin]")
{
    // REJECTS: a check written as `bandwidth <= 0 || bandwidth >= min_rate`,
    // which is false both ways for a NaN and lets it through.
    const SignalDecoderSet set = scan_one("nanbandwidth", kTestSignalDecoderNanBandwidth);
    require_refused(set, PluginRefusal::DescriptorRejected,
                    file_name(kTestSignalDecoderNanBandwidth));
}

TEST_CASE("A signal decoder plugin that names no mode is refused", "[plugin]")
{
    const SignalDecoderSet set = scan_one("nomodes", kTestSignalDecoderNoModes);
    require_refused(set, PluginRefusal::OffersNothing, file_name(kTestSignalDecoderNoModes));
}

// ---------------------------------------------------------------------------
// Loading and finding
// ---------------------------------------------------------------------------

TEST_CASE("A correct signal decoder plugin loads with what it declared", "[plugin]")
{
    const SignalDecoderSet set = scan_one("good", kTestSignalDecoderGood);
    INFO(set.status_line());
    REQUIRE_FALSE(set.empty());
    REQUIRE(set.reports().size() == 1);

    const SignalDecoderReport& report = set.reports()[0];
    INFO(report.detail);
    REQUIRE(report.loaded);
    REQUIRE(report.refusal == PluginRefusal::None);
    REQUIRE(report.abi_version == RV_SIGNAL_DECODER_ABI_VERSION);
    REQUIRE_FALSE(report.detail.empty());
    REQUIRE(report.info.has_value());

    const SignalDecoderInfo& info = *report.info;
    REQUIRE(info.name == kName);
    REQUIRE(info.version == "1.0");
    REQUIRE(info.output_rate == 44'100);
    REQUIRE(info.output_channels == 2);
    REQUIRE(info.bandwidth_hz == 200'000.0);
    REQUIRE(info.min_rate == 240'000.0);
    REQUIRE(info.preferred_rate == 250'000.0);
    REQUIRE(info.max_rate == 1'000'000.0);
    REQUIRE(info.modes == std::vector<std::string>{"wfm", "nfm"});

    REQUIRE(info.serves("wfm"));
    REQUIRE(info.serves("nfm"));
    REQUIRE_FALSE(info.serves("usb"));
    // REJECTS: a search of the plugin's own string for the mode's letters.
    REQUIRE_FALSE(info.serves("fm"));

    REQUIRE(contains(set.status_line(), kName));
}

TEST_CASE("Two files with one signal decoder plugin name load and the first is found",
          "[plugin]")
{
    const std::filesystem::path dir = case_directory("two");
    // Installed out of order, so that the order found is the scan's.
    install(dir, kTestSignalDecoderTooFast);
    install(dir, kTestSignalDecoderOldAbi);
    install(dir, kTestSignalDecoderGood);

    const SignalDecoderSet set = scan(dir);
    INFO(set.status_line());
    REQUIRE(set.reports().size() == 3);
    REQUIRE(set.reports()[0].path.filename().string() == file_name(kTestSignalDecoderGood));
    REQUIRE(set.reports()[0].loaded);
    REQUIRE(set.reports()[1].path.filename().string() == file_name(kTestSignalDecoderOldAbi));
    REQUIRE_FALSE(set.reports()[1].loaded);
    REQUIRE(set.reports()[2].path.filename().string() == file_name(kTestSignalDecoderTooFast));
    REQUIRE(set.reports()[2].loaded);
    REQUIRE_FALSE(set.status_line().empty());

    // The preferred rate is what tells the two apart.
    const SignalDecoderInfo* const by_mode = set.find("", "nfm");
    REQUIRE(by_mode != nullptr);
    REQUIRE(by_mode->preferred_rate == 250'000.0);
    const SignalDecoderInfo* const by_name = set.find(kName, "wfm");
    REQUIRE(by_name != nullptr);
    REQUIRE(by_name->preferred_rate == 250'000.0);

    REQUIRE(set.find("", "usb") == nullptr);
    REQUIRE(set.find(kName, "usb") == nullptr);
    REQUIRE(set.find("nobody", "wfm") == nullptr);
}

TEST_CASE("Opening a signal decoder plugin that is not loaded or declines fails in words",
          "[plugin]")
{
    const SignalDecoderSet set = scan_one("refuse", kTestSignalDecoderRefuse);
    REQUIRE_FALSE(set.empty());

    const auto declined = set.open(kName, fixture_rate(), kCenterHz, kMaxBlock);
    REQUIRE_FALSE(declined.has_value());
    INFO(declined.error().message);
    REQUIRE((contains(declined.error().message, kName) ||
             contains(declined.error().message, file_name(kTestSignalDecoderRefuse))));

    const auto unknown = set.open("nobody", fixture_rate(), kCenterHz, kMaxBlock);
    REQUIRE_FALSE(unknown.has_value());
    INFO(unknown.error().message);
    REQUIRE(contains(unknown.error().message, "nobody"));
}

// ---------------------------------------------------------------------------
// The rate
// ---------------------------------------------------------------------------

TEST_CASE("A signal decoder plugin gets the lowest rate at or above its preferred one",
          "[plugin]")
{
    // Division by 10 would give 240000, which is in range and below 250000.
    require_rate(wants(200e3, 240e3, 250e3, 1e6), kSourceRate, 9, 800'000, 3);

    const SignalDecoderInfo odd = wants(400e3, 744'187.5, 744'187.5, 1.5e6);
    require_rate(odd, 2'400'000, 3, 800'000, 1);
    require_rate(odd, 2'048'000, 2, 1'024'000, 1);

    // An exact match with the preferred rate is at it, not above it.
    require_rate(wants(200e3, 240e3, 300e3, 1e6), kSourceRate, 8, 300'000, 1);
}

TEST_CASE("A signal decoder plugin rate that is not whole stays a fraction in lowest terms",
          "[plugin]")
{
    const SignalDecoderInfo info = wants(200e3, 240e3, 340e3, 1e6);
    require_rate(info, kSourceRate, 7, 2'400'000, 7);
    const auto rate = choose_signal_decoder_rate(info, kSourceRate);
    REQUIRE(rate.has_value());
    REQUIRE(std::abs(rate->hz() - 342'857.142857) < 1e-3);
}

TEST_CASE("A signal decoder plugin falls back to the highest rate below its preferred one",
          "[plugin]")
{
    // The source itself is below the preferred rate.
    require_rate(wants(200e3, 240e3, 5e6, 8e6), 1'000'000, 1, 1'000'000, 1);
    // The source is above the range and half of it is below the preferred.
    require_rate(wants(200e3, 240e3, 700e3, 900e3), 1'000'000, 2, 500'000, 1);
}

TEST_CASE("A signal decoder plugin bandwidth must fit the flat part of the filter", "[plugin]")
{
    const SignalDecoderInfo info = wants(230e3, 240e3, 240e3, 1e6);
    // 240000 is preferred, and only 216000 of it is flat after a division.
    require_rate(info, kSourceRate, 9, 800'000, 3);
    // Undivided there is no filter, so the whole 240000 is there.
    require_rate(info, 240'000, 1, 240'000, 1);
}

TEST_CASE("A source too slow for a signal decoder plugin is refused in words", "[plugin]")
{
    const auto slow = choose_signal_decoder_rate(wants(200e3, 240e3, 250e3, 1e6), 200'000);
    REQUIRE_FALSE(slow.has_value());
    INFO(slow.error().message);
    REQUIRE(contains(slow.error().message, "rate-case"));

    const SignalDecoderSet set = scan_one("toofast", kTestSignalDecoderTooFast);
    const SignalDecoderInfo* const info = set.find(kName, "wfm");
    REQUIRE(info != nullptr);
    const auto refused = choose_signal_decoder_rate(*info, kSourceRate);
    REQUIRE_FALSE(refused.has_value());
    INFO(refused.error().message);
    REQUIRE(contains(refused.error().message, kName));
}

// ---------------------------------------------------------------------------
// One decoder
// ---------------------------------------------------------------------------

TEST_CASE("A signal decoder plugin locks on a carrier and lets go of silence", "[plugin]")
{
    const SignalDecoderSet set = scan_one("lock", kTestSignalDecoderGood);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    REQUIRE(decoder->info().name == kName);
    Feed feed(*decoder);

    const auto before = decoder->state();
    REQUIRE(before.has_value());
    REQUIRE_FALSE(before->locked);
    REQUIRE_FALSE(before->audio);
    REQUIRE(before->quality < 0.2F);
    REQUIRE(before->program == std::optional<std::uint32_t>(1));
    const auto no_programs = decoder->programs();
    REQUIRE(no_programs.has_value());
    REQUIRE(no_programs->empty());

    for (std::uint64_t i = 1; i < kBlocksToLock; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
    }
    const auto almost = decoder->state();
    REQUIRE(almost.has_value());
    REQUIRE_FALSE(almost->locked);

    REQUIRE(feed.send(kCarrier).has_value());
    const auto locked = decoder->state();
    REQUIRE(locked.has_value());
    REQUIRE(locked->locked);
    REQUIRE(locked->audio);
    REQUIRE(locked->quality > 0.8F);
    REQUIRE(locked->program_revision != before->program_revision);
    REQUIRE(locked->text_revision != before->text_revision);

    for (std::uint64_t i = 0; i < kBlocksToLock; ++i) {
        REQUIRE(feed.send(0.0F).has_value());
    }
    const auto after = decoder->state();
    REQUIRE(after.has_value());
    REQUIRE_FALSE(after->locked);
    REQUIRE_FALSE(after->audio);
    REQUIRE(after->text_revision != locked->text_revision);
    const auto text = decoder->text();
    REQUIRE(text.has_value());
    REQUIRE(text->station.empty());
    REQUIRE(text->title.empty());
    REQUIRE_FALSE(text->status.empty());
}

TEST_CASE("A signal decoder plugin hands over audio in step with its samples", "[plugin]")
{
    const SignalDecoderSet set = scan_one("audio", kTestSignalDecoderGood);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);

    constexpr std::uint64_t kBlocks = 200;
    std::vector<float> audio;
    for (std::uint64_t i = 0; i < kBlocks; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
        REQUIRE(decoder->read_audio(audio).has_value());
    }

    // The block that completes the lock is the first to make audio.
    constexpr std::uint64_t kFrames = (kBlocks - kBlocksToLock + 1) * kMaxBlock;
    constexpr std::uint64_t kMade = kFrames * 44'100 * 3 / 800'000;
    constexpr std::uint64_t kHanded = kMade / 4'410 * 4'410;
    REQUIRE(audio.size() == kHanded * 2);

    // REJECTS: a host that loses, repeats or reorders a piece of a burst that
    // does not fit its own buffer.
    double worst = 0.0;
    for (std::size_t i = 0; i < audio.size() / 2; ++i) {
        const double expected =
            0.25 * std::sin(2.0 * std::numbers::pi * 1'000.0 * static_cast<double>(i) / 44'100.0);
        worst = std::max(worst, std::abs(static_cast<double>(audio[i * 2]) - expected));
        worst = std::max(worst, std::abs(static_cast<double>(audio[i * 2 + 1]) - expected));
    }
    REQUIRE(worst < 1e-5);

    // Nothing is left, and what was there is kept.
    REQUIRE(decoder->read_audio(audio).has_value());
    REQUIRE(audio.size() == kHanded * 2);
}

TEST_CASE("A signal decoder plugin changes program and its text follows", "[plugin]")
{
    const SignalDecoderSet set = scan_one("programs", kTestSignalDecoderGood);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    feed.lock();

    const auto programs = decoder->programs();
    REQUIRE(programs.has_value());
    REQUIRE(programs->size() == 3);
    REQUIRE((*programs)[0].id == 1);
    REQUIRE((*programs)[0].name == "Test One");
    REQUIRE((*programs)[1].id == 2);
    REQUIRE((*programs)[1].name == "Test Two");
    REQUIRE((*programs)[2].id == 7);
    REQUIRE((*programs)[2].name == "Silent");

    const auto text = decoder->text();
    REQUIRE(text.has_value());
    REQUIRE(text->station == "Test Station");
    REQUIRE(text->title == "Title 1");
    REQUIRE(text->artist == "Test Artist");
    // One key with nothing set and one the plugin does not know: neither is a
    // failure.
    REQUIRE(text->album.empty());
    REQUIRE(text->genre.empty());
    REQUIRE(text->status == "gaps 0 retunes 0 rate 800000/3 center 97100000");

    const auto before = decoder->state();
    REQUIRE(before.has_value());

    const auto unknown = decoder->select_program(99);
    REQUIRE(unknown.has_value());
    REQUIRE_FALSE(*unknown);
    const auto unchanged = decoder->state();
    REQUIRE(unchanged.has_value());
    REQUIRE(unchanged->program == std::optional<std::uint32_t>(1));

    // Enough held of program 1 that keeping it would show.
    for (int i = 0; i < 20; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
    }
    const auto chosen = decoder->select_program(2);
    REQUIRE(chosen.has_value());
    REQUIRE(*chosen);
    std::vector<float> audio;
    REQUIRE(decoder->read_audio(audio).has_value());
    REQUIRE(audio.empty());

    const auto after = decoder->state();
    REQUIRE(after.has_value());
    REQUIRE(after->program == std::optional<std::uint32_t>(2));
    REQUIRE(after->text_revision != before->text_revision);
    const auto second = decoder->text();
    REQUIRE(second.has_value());
    REQUIRE(second->title == "Title 2");

    // 2000 Hz is 200 cycles to a piece of 4410 frames.
    for (int i = 0; i < 20; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
    }
    REQUIRE(decoder->read_audio(audio).has_value());
    REQUIRE_FALSE(audio.empty());
    const std::size_t pieces = audio.size() / 2 / 4'410;
    REQUIRE(audio.size() == pieces * 4'410 * 2);
    const std::size_t crossings = rising_crossings(audio);
    REQUIRE(crossings + 1 >= pieces * 200);
    REQUIRE(crossings <= pieces * 200 + 1);

    // A program that is silent on purpose still has audio to hear.
    const auto silent = decoder->select_program(7);
    REQUIRE(silent.has_value());
    REQUIRE(*silent);
    for (int i = 0; i < 20; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
    }
    audio.clear();
    REQUIRE(decoder->read_audio(audio).has_value());
    REQUIRE_FALSE(audio.empty());
    REQUIRE(std::all_of(audio.begin(), audio.end(), [](float v) { return v == 0.0F; }));
    const auto quiet = decoder->state();
    REQUIRE(quiet.has_value());
    REQUIRE(quiet->audio);
}

TEST_CASE("A signal decoder plugin is told of a gap once and of a retune", "[plugin]")
{
    const SignalDecoderSet set = scan_one("flags", kTestSignalDecoderGood);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    feed.lock();
    const auto chosen = decoder->select_program(2);
    REQUIRE(chosen.has_value());
    REQUIRE(*chosen);

    // REJECTS: a host that splits a long block and repeats the flag and the
    // loss on every part, or does not move first_frame along.
    REQUIRE(feed.gap(kCarrier, 1'000, std::size_t{kMaxBlock} * 3 + 17).has_value());
    REQUIRE(feed.send(kCarrier).has_value());
    const auto after_gap = decoder->state();
    REQUIRE(after_gap.has_value());
    REQUIRE(after_gap->locked);
    REQUIRE(after_gap->program == std::optional<std::uint32_t>(2));
    const auto gap_text = decoder->text();
    REQUIRE(gap_text.has_value());
    REQUIRE(gap_text->status == "gaps 1 retunes 0 rate 800000/3 center 97100000");

    REQUIRE(feed.retune(kCarrier, 98'500'000).has_value());
    const auto after_retune = decoder->state();
    REQUIRE(after_retune.has_value());
    REQUIRE_FALSE(after_retune->locked);
    REQUIRE(after_retune->program == std::optional<std::uint32_t>(1));
    REQUIRE(after_retune->program_revision != after_gap->program_revision);
    REQUIRE(after_retune->text_revision != after_gap->text_revision);
    const auto programs = decoder->programs();
    REQUIRE(programs.has_value());
    REQUIRE(programs->empty());
    const auto retune_text = decoder->text();
    REQUIRE(retune_text.has_value());
    REQUIRE(retune_text->station.empty());
    REQUIRE(retune_text->status == "gaps 1 retunes 1 rate 800000/3 center 98500000");
}

TEST_CASE("The signal decoder plugin fixture catches a host that breaks the rules", "[plugin]")
{
    const SignalDecoderSet set = scan_one("host", kTestSignalDecoderGood);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    REQUIRE(feed.send(kCarrier).has_value());

    SECTION("frames lost without a word")
    {
        feed.skip(10);
        REQUIRE_FALSE(feed.send(kCarrier).has_value());
    }

    SECTION("a call from another thread")
    {
        bool taken = true;
        std::thread other([&] { taken = feed.send(kCarrier).has_value(); });
        other.join();
        REQUIRE_FALSE(taken);
    }

    REQUIRE_FALSE(feed.send(kCarrier).has_value());
}

TEST_CASE("A signal decoder plugin stays loaded while a decoder of it is open", "[plugin]")
{
    std::unique_ptr<SignalDecoder> decoder;
    {
        const SignalDecoderSet set = scan_one("lifetime", kTestSignalDecoderGood);
        decoder = open_fixture(set);
    }
    Feed feed(*decoder);
    feed.lock();
}

// ---------------------------------------------------------------------------
// Plugins that break while open
// ---------------------------------------------------------------------------

TEST_CASE("A signal decoder plugin that reports too much audio is finished", "[plugin]")
{
    const SignalDecoderSet set = scan_one("overrun", kTestSignalDecoderOverrun);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    REQUIRE(feed.send(kCarrier).has_value());

    std::vector<float> audio;
    const Status read = decoder->read_audio(audio);
    REQUIRE_FALSE(read.has_value());
    const std::string sentence = read.error().message;
    REQUIRE_FALSE(sentence.empty());

    const Status processed = feed.send(kCarrier);
    REQUIRE_FALSE(processed.has_value());
    REQUIRE(processed.error().message == sentence);
    const auto state = decoder->state();
    REQUIRE_FALSE(state.has_value());
    REQUIRE(state.error().message == sentence);
    const auto selected = decoder->select_program(1);
    REQUIRE_FALSE(selected.has_value());
    REQUIRE(selected.error().message == sentence);
}

TEST_CASE("A signal decoder plugin whose process fails is not called again", "[plugin]")
{
    const SignalDecoderSet set = scan_one("fails", kTestSignalDecoderFails);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    for (int i = 0; i < 20; ++i) {
        REQUIRE(feed.send(kCarrier).has_value());
    }

    const Status failed = feed.send(kCarrier);
    REQUIRE_FALSE(failed.has_value());
    const std::string sentence = failed.error().message;
    REQUIRE_FALSE(sentence.empty());

    // The fixture would answer both of these if it were asked, so a failure
    // here is the host's memory and not the plugin's.
    const auto state = decoder->state();
    REQUIRE_FALSE(state.has_value());
    REQUIRE(state.error().message == sentence);
    const auto text = decoder->text();
    REQUIRE_FALSE(text.has_value());
    REQUIRE(text.error().message == sentence);
}

TEST_CASE("Bad text from a signal decoder plugin comes out as valid UTF-8", "[plugin]")
{
    const SignalDecoderSet set = scan_one("badtext", kTestSignalDecoderBadText);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);
    feed.lock();

    const auto text = decoder->text();
    REQUIRE(text.has_value());
    REQUIRE(valid_utf8(text->title));
    // The other keys are sound and are not lost with it.
    REQUIRE(text->station == "Test Station");
    REQUIRE(text->artist == "Test Artist");
    REQUIRE(feed.send(kCarrier).has_value());
}

TEST_CASE("The slow signal decoder plugin fixture is slow and otherwise sound", "[plugin]")
{
    const SignalDecoderSet set = scan_one("slow", kTestSignalDecoderSlow);
    const std::unique_ptr<SignalDecoder> decoder = open_fixture(set);
    Feed feed(*decoder);

    const auto start = std::chrono::steady_clock::now();
    REQUIRE(feed.send(kCarrier).has_value());
    const auto took = std::chrono::steady_clock::now() - start;
    REQUIRE((took >= std::chrono::milliseconds(150)));
    REQUIRE(decoder->state().has_value());
}
