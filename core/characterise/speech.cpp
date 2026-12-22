// core/characterise/speech.h has the model; this is the arithmetic.

#include "core/characterise/speech.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <format>
#include <numbers>
#include <span>
#include <vector>

#include "core/characterise/transform.h"

namespace revenant::characterise {
namespace {

constexpr double kAudioLowHz = 300.0;
constexpr double kAudioHighHz = 3'000.0;
constexpr double kFrameSeconds = 0.040;
constexpr double kHopSeconds = 0.010;
constexpr double kPitchLowHz = 75.0;
constexpr double kPitchHighHz = 350.0;
constexpr std::array<double, 6> kBandEdges = {300.0, 600.0, 1'000.0, 1'500.0, 2'100.0, 3'000.0};
constexpr std::size_t kBands = kBandEdges.size() - 1;

// A frame is voiced when its strongest pitch lag stands this far above the
// lowest point under it. A tone's magnitude is flat over lag, so it is not.
constexpr double kVoicedContrast = 0.45;

// The gates, each looser than nearly all of the speech measured: 4.5 dB is
// what speech on AM at 12 dB keeps, and the others sit under its first
// percentile.
constexpr double kLeastRangeDb = 4.5;
constexpr double kLeastQuiet = 0.15;
constexpr double kLeastTimbreDb = 1.6;
constexpr double kLeastVoiced = 0.04;

// Ceilings on the two pitch figures that have no natural one, so a pitch
// track on noise cannot outweigh everything else.
constexpr double kSpreadCeiling = 12.0;
constexpr double kRoughCeiling = 3.0;

// The fitted weights. core/characterise/speech.h says on what.
constexpr double kWeightBias = -7.02;
constexpr double kWeightGlide = 6.105;
constexpr double kWeightQuiet = 7.836;
constexpr double kWeightSyllabic = 4.859;
constexpr double kWeightSpread = -0.193;
constexpr double kWeightRough = -0.439;
constexpr double kWeightSteady = -2.69;

[[nodiscard]] std::vector<double> low_pass(double cutoff_hz, double rate, int half) {
    std::vector<double> taps(static_cast<std::size_t>(2 * half + 1));
    double sum = 0.0;
    for (int k = -half; k <= half; ++k) {
        const double x = 2.0 * cutoff_hz / rate * static_cast<double>(k);
        const double sinc = k == 0 ? 1.0 : std::sin(std::numbers::pi * x) / (std::numbers::pi * x);
        const double window = 0.54 + 0.46 * std::cos(std::numbers::pi * k / half);
        taps[static_cast<std::size_t>(k + half)] = sinc * window;
        sum += sinc * window;
    }
    for (double& tap : taps) {
        tap /= sum;
    }
    return taps;
}

template <typename T>
[[nodiscard]] std::vector<T> filtered(const std::vector<T>& in, const std::vector<double>& taps,
                                      std::size_t step) {
    const std::size_t half = taps.size() / 2;
    std::vector<T> out;
    if (in.size() < taps.size()) {
        return out;
    }
    out.reserve((in.size() - taps.size()) / step + 1);
    for (std::size_t n = half; n + half < in.size(); n += step) {
        T acc{};
        for (std::size_t k = 0; k < taps.size(); ++k) {
            acc += taps[k] * in[n + k - half];
        }
        out.push_back(acc);
    }
    return out;
}

[[nodiscard]] std::vector<double> demodulate(const std::vector<Complex64>& channel, double rate,
                                             SpeechDemod demod, double occupied_hz) {
    std::vector<double> audio(channel.size());
    switch (demod) {
        case SpeechDemod::None: break;
        case SpeechDemod::Am:
            for (std::size_t n = 0; n < channel.size(); ++n) {
                audio[n] = std::abs(channel[n]);
            }
            break;
        case SpeechDemod::Fm:
            for (std::size_t n = 1; n < channel.size(); ++n) {
                audio[n] = std::arg(channel[n] * std::conj(channel[n - 1]));
            }
            break;
        case SpeechDemod::Usb:
        case SpeechDemod::Lsb: {
            // Moved up so the middle of the occupied band lands in the middle
            // of a voice channel. The true carrier is not known here and need
            // not be: the pitch reading does not depend on it.
            const double shift = kAudioLowHz + 0.5 * std::clamp(occupied_hz, 1'000.0, 2'700.0);
            const double step = 2.0 * std::numbers::pi * shift / rate;
            for (std::size_t n = 0; n < channel.size(); ++n) {
                const Complex64 sample =
                    demod == SpeechDemod::Usb ? channel[n] : std::conj(channel[n]);
                const double phase =
                    std::fmod(step * static_cast<double>(n), 2.0 * std::numbers::pi);
                audio[n] = (sample * std::polar(1.0, phase)).real();
            }
            break;
        }
    }
    double mean = 0.0;
    for (const double x : audio) {
        mean += x;
    }
    mean /= static_cast<double>(audio.size());
    for (double& x : audio) {
        x -= mean;
    }
    return audio;
}

struct Frame {
    double power = 0.0;
    double contrast = 0.0;
    double pitch_hz = 0.0;
    std::array<double, kBands> band_db{};
};

[[nodiscard]] double percentile(std::vector<double> values, double at) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(at * static_cast<double>(values.size() - 1))];
}

}  // namespace

Expected<SpeechReading> measure_speech(dsp::ConstComplexSpan extract, dsp::SampleRate rate,
                                       SpeechDemod demod, double occupied_hz) {
    SpeechReading out;
    if (demod == SpeechDemod::None) {
        return fail("measure_speech was not told how to demodulate the signal");
    }
    if (rate < 8'000) {
        return fail(std::format("measure_speech needs 8000 S/s or more, got {}", rate));
    }
    if (extract.size() < static_cast<std::size_t>(rate)) {
        return out;
    }
    const double r = static_cast<double>(rate);

    double half_width = 0.0;
    switch (demod) {
        case SpeechDemod::None: break;
        case SpeechDemod::Am: half_width = 3'200.0; break;
        case SpeechDemod::Fm: half_width = std::clamp(0.6 * occupied_hz, 4'000.0, 8'000.0); break;
        case SpeechDemod::Usb:
        case SpeechDemod::Lsb: half_width = 1'500.0; break;
    }
    half_width = std::min(half_width, 0.24 * r);

    std::vector<Complex64> channel(extract.begin(), extract.end());
    channel = filtered(channel, low_pass(half_width, r, 32 * static_cast<int>(rate / 12'000 + 1)), 1);
    std::vector<double> audio = demodulate(channel, r, demod, occupied_hz);

    const std::size_t step = std::max<std::size_t>(1, static_cast<std::size_t>(rate / 8'000));
    const double a = r / static_cast<double>(step);
    if (step > 1) {
        audio = filtered(audio, low_pass(3'500.0, r, 16 * static_cast<int>(step)), step);
    }

    const auto frame = static_cast<std::size_t>(kFrameSeconds * a);
    const auto hop = static_cast<std::size_t>(kHopSeconds * a);
    std::size_t size = 1;
    while (size < 2 * frame) {
        size *= 2;
    }
    if (audio.size() < frame + hop) {
        return out;
    }
    const std::vector<double> window = hann_window(frame);

    std::vector<Complex64> work(size);
    const double bin_hz = a / static_cast<double>(size);
    const auto lag_low = static_cast<std::size_t>(a / kPitchHighHz);
    const auto lag_high = std::min(static_cast<std::size_t>(std::ceil(a / kPitchLowHz)), frame - 2);
    std::vector<double> window_lag(lag_high + 2);
    for (std::size_t lag = 0; lag < window_lag.size(); ++lag) {
        double acc = 0.0;
        for (std::size_t n = 0; n + lag < frame; ++n) {
            acc += window[n] * window[n + lag];
        }
        window_lag[lag] = acc;
    }

    std::vector<Frame> frames;
    std::vector<double> lagged(lag_high + 2);
    for (std::size_t at = 0; at + frame <= audio.size(); at += hop) {
        std::fill(work.begin(), work.end(), Complex64{});
        for (std::size_t n = 0; n < frame; ++n) {
            work[n] = audio[at + n] * window[n];
        }
        fft_in_place(work);

        Frame one;
        std::array<double, kBands> bands{};
        for (std::size_t k = 0; k < size; ++k) {
            const double f = static_cast<double>(k) * bin_hz;
            const double p = k < size / 2 && f >= kAudioLowHz && f <= kAudioHighHz
                                 ? std::norm(work[k])
                                 : 0.0;
            work[k] = p;
            one.power += p;
            for (std::size_t b = 0; b < kBands && p > 0.0; ++b) {
                if (f >= kBandEdges[b] && f < kBandEdges[b + 1]) {
                    bands[b] += p;
                }
            }
        }
        if (!(one.power > 0.0)) {
            frames.push_back(one);
            continue;
        }
        for (std::size_t b = 0; b < kBands; ++b) {
            one.band_db[b] = 10.0 * std::log10(bands[b] / one.power + 1.0e-4);
        }
        // The one-sided power spectrum transformed again is the autocorrelation
        // of the analytic audio, conjugated.
        fft_in_place(work);
        for (std::size_t lag = 0; lag < lagged.size(); ++lag) {
            lagged[lag] =
                std::abs(work[lag]) / one.power * window_lag[0] / std::max(window_lag[lag], 1.0e-9);
        }
        double best = 0.0;
        for (std::size_t lag = lag_low; lag <= lag_high; ++lag) {
            best = std::max(best, lagged[lag]);
        }
        // The shortest lag that comes near the best one, because twice a
        // pitch period correlates as well as one does.
        for (std::size_t lag = lag_low; lag <= lag_high; ++lag) {
            if (lagged[lag] < 0.88 * best || lagged[lag] < lagged[lag - 1] ||
                lagged[lag] < lagged[lag + 1]) {
                continue;
            }
            double dip = lagged[lag];
            for (std::size_t under = lag / 4; under <= 3 * lag / 4; ++under) {
                dip = std::min(dip, lagged[under]);
            }
            const double left = lagged[lag - 1];
            const double right = lagged[lag + 1];
            const double curve = left - 2.0 * lagged[lag] + right;
            const double shift = curve < 0.0 ? 0.5 * (left - right) / curve : 0.0;
            one.contrast = std::min(1.0, lagged[lag]) - dip;
            one.pitch_hz = a / (static_cast<double>(lag) + shift);
            break;
        }
        frames.push_back(one);
    }

    std::vector<double> powers;
    for (const Frame& one : frames) {
        powers.push_back(one.power);
    }
    const double loud = percentile(powers, 0.95);
    if (!(loud > 0.0)) {
        return out;
    }
    out.measured = true;

    const double floor = percentile(powers, 0.05);
    const double talk = floor + 0.1 * (loud - floor);
    const auto active = [&](const Frame& one) { return one.power >= talk; };
    const auto voiced = [&](const Frame& one) { return active(one) && one.contrast >= kVoicedContrast; };

    double actives = 0.0;
    double voiceds = 0.0;
    double quiets = 0.0;
    std::array<double, kBands> mean{};
    std::vector<double> pitches;
    for (const Frame& one : frames) {
        quiets += one.power < talk ? 1.0 : 0.0;
        if (!active(one)) {
            continue;
        }
        actives += 1.0;
        for (std::size_t b = 0; b < kBands; ++b) {
            mean[b] += one.band_db[b];
        }
        if (voiced(one)) {
            voiceds += 1.0;
            pitches.push_back(12.0 * std::log2(one.pitch_hz / 100.0));
        }
    }
    const double count = static_cast<double>(frames.size());
    out.quiet = quiets / count;
    out.range_db = 10.0 * std::log10(loud / std::max(floor, 1.0e-6 * loud));
    out.voiced = voiceds / actives;
    out.pitch_spread =
        std::min(percentile(pitches, 0.9) - percentile(pitches, 0.1), kSpreadCeiling);

    double timbre = 0.0;
    for (const Frame& one : frames) {
        if (active(one)) {
            for (std::size_t b = 0; b < kBands; ++b) {
                const double d = one.band_db[b] - mean[b] / actives;
                timbre += d * d;
            }
        }
    }
    out.timbre_db = std::sqrt(timbre / (actives * static_cast<double>(kBands)));

    double pairs = 0.0;
    double glides = 0.0;
    double steadies = 0.0;
    double rough = 0.0;
    double rough_count = 0.0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (!voiced(frames[i])) {
            continue;
        }
        if (i + 4 < frames.size() && voiced(frames[i + 4])) {
            const double moved =
                std::abs(12.0 * std::log2(frames[i + 4].pitch_hz / frames[i].pitch_hz));
            pairs += 1.0;
            glides += moved >= 0.2 && moved < 3.0 ? 1.0 : 0.0;
            steadies += moved < 0.1 ? 1.0 : 0.0;
            if (moved < 3.0 && voiced(frames[i + 2])) {
                const double bend = 12.0 * std::log2(frames[i + 2].pitch_hz * frames[i + 2].pitch_hz /
                                                     (frames[i].pitch_hz * frames[i + 4].pitch_hz));
                rough += std::abs(bend);
                rough_count += 1.0;
            }
        }
    }
    if (pairs > 0.0) {
        out.glide = glides / pairs;
        out.steady = steadies / pairs;
    }
    out.rough = rough_count > 0.0 ? std::min(rough / rough_count, kRoughCeiling) : kRoughCeiling;

    // The envelope's movement between 2 and 8 Hz over its movement up to 50.
    std::size_t envelope_size = 1;
    while (envelope_size < 2 * frames.size()) {
        envelope_size *= 2;
    }
    std::vector<Complex64> envelope(envelope_size);
    double amplitude_mean = 0.0;
    for (const Frame& one : frames) {
        amplitude_mean += std::sqrt(one.power);
    }
    amplitude_mean /= count;
    const std::vector<double> long_window = hann_window(frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        envelope[i] = (std::sqrt(frames[i].power) / amplitude_mean - 1.0) * long_window[i];
    }
    fft_in_place(envelope);
    double inside = 0.0;
    double all = 0.0;
    for (std::size_t k = 1; k < envelope_size / 2; ++k) {
        const double f = static_cast<double>(k) / (kHopSeconds * static_cast<double>(envelope_size));
        const double p = std::norm(envelope[k]);
        all += p;
        inside += f >= 2.0 && f <= 8.0 ? p : 0.0;
    }
    out.syllabic = all > 0.0 ? inside / all : 0.0;

    if (out.range_db >= kLeastRangeDb && out.quiet >= kLeastQuiet &&
        out.timbre_db >= kLeastTimbreDb && out.voiced >= kLeastVoiced) {
        const double score = kWeightBias + kWeightGlide * out.glide + kWeightSteady * out.steady +
                             kWeightQuiet * out.quiet + kWeightSyllabic * out.syllabic +
                             kWeightSpread * out.pitch_spread + kWeightRough * out.rough;
        out.confidence = 1.0 / (1.0 + std::exp(-score));
    }
    return out;
}

}  // namespace revenant::characterise
