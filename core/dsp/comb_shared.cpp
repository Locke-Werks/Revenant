// The host side of core/dsp/comb_shared.h: the channel filter, the factor
// model, what counts as a comb, and the canceller that plans the passes.

#include "core/dsp/comb_shared.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <numbers>
#include <numeric>
#include <tuple>

namespace revenant::dsp {

namespace {

using Cd = std::complex<double>;
constexpr double kTwoPi = 2.0 * std::numbers::pi;

// The channel filter. A Kaiser window of beta 5.65 puts the stop band 60 dB
// down, and over kCombFrameSpan hops its transition is 0.113 of the frame rate
// either side of the cut. Cut at 0.341 the stop band starts at 0.454, inside
// the half frame rate, so nothing folds and the rebuilt waveform has no images.
constexpr double kKaiserBeta = 5.65;
constexpr double kCut = 0.341;
constexpr double kPass = 0.228;
constexpr double kStop = 0.454;

// The least frame rate that carries the 1.5 kHz either side of a line where
// the mains-switched comb has its power, and the least accepted when the lines
// stand too close for that.
constexpr double kFrameRateHz = 8'300.0;

// Detected spacings are halved for the search when that leaves no more lines
// than this: a supply's odd half-harmonics are often there and too weak to be
// detected on their own.
constexpr double kHalvedLines = 200.0;

// How long a comb is listened to before the first fit, before it is judged,
// and the model's memory, seconds.
constexpr double kListenSeconds = 0.5;
constexpr double kJudgeSeconds = 1.6;
constexpr double kMemorySeconds = 1.0;

// The spacing tracker's fading memory: about eight blocks.
constexpr double kFade = 0.88;

// The oscillators must be this near the tracked comb, cycles at the outermost
// line, before anything is subtracted.
constexpr double kInStepCycles = 0.03;

// A comb that has not been worth taking out for this long is let go.
constexpr double kLostSeconds = 3.0;

// A grid that was no comb is not looked at again for this long, doubling.
constexpr double kRefusedSeconds = 8.0;
constexpr std::uint32_t kRefusedDoublings = 4;

// A detected line this near a held one is that line: inside the channel.
constexpr double kSameChannelHz = 1'500.0;

// Two grids this near in spacing are one supply's: a comb and its image about
// some clock of the receiver's. A model measures its spacing to a few
// millihertz.
constexpr double kSameSpacingHz = 0.02;

// How long a grid in order but off the multiples waits for another that is
// still being judged, whose image it may be.
constexpr double kWaitSeconds = 4.0;

// Frames in one power spectrum of a line's channel.
constexpr std::uint32_t kSegment = 128;
// A block that holds less than this share of what was foretold may have slipped.
constexpr double kSlipped = 0.6;
// And below this the time loop coasts.
constexpr double kSteers = 0.2;
// Below this many frames in a block a line cannot be told from what is beside it.
constexpr std::uint32_t kFewestFrames = 16;
// A line whose power came out above this share of what went in is left alone
// for so long.
constexpr double kNoWeaker = 1.01;
constexpr double kHoldSeconds = 2.0;

// A steady carrier within a few tenths of a hertz of a line looks, for as long
// as the model remembers, like the steady part of the comb, and the fit gives
// that line a share to match. A comb's lines grow and shrink over many lines, so
// what the ones around a line do not have is not the comb's. Up to twice the
// power of the second strongest of the eight nearest a line's share is taken
// whole, and from four times not at all: a comb line left under a station is
// the lesser harm. Second strongest, since lines often alternate and one
// neighbour may have a station of its own. Near the end of a grid the eight are
// mostly on one side and a comb still growing that way stands three times over
// them, so there it is twice as much. On the recordings no line passed 1.6.
constexpr std::uint32_t kSupportLines = 8;
constexpr double kSupported = 2.0;
constexpr double kUnsupported = 4.0;

[[nodiscard]] double turn(double cycles) { return cycles - std::floor(cycles); }
[[nodiscard]] double nearest(double cycles) { return cycles - std::round(cycles); }
[[nodiscard]] double to_db(double ratio) { return 10.0 * std::log10(std::max(ratio, 1e-12)); }

[[nodiscard]] double bessel_i0(double x) {
    double sum = 1.0;
    double term = 1.0;
    for (int k = 1; k < 60; ++k) {
        term *= (x / (2.0 * k)) * (x / (2.0 * k));
        sum += term;
    }
    return sum;
}

// The products the block loops take, written out: the library's multiply minds
// infinities and costs ten times as much.
[[nodiscard]] inline Cd times(const Cd& a, const Cd& b) {
    return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()};
}
[[nodiscard]] inline Cd times_conj(const Complex32& a, const Complex32& b) {
    const double ar = a.real();
    const double ai = a.imag();
    const double br = b.real();
    const double bi = b.imag();
    return {ar * br + ai * bi, ai * br - ar * bi};
}

// Multiplies a row by a phasor that turns by `step` a frame.
void turn(std::span<Complex32> row, Cd phasor, const Cd& step) {
    for (Complex32& v : row) {
        v = Complex32(times(Cd(v), phasor));
        phasor = times(phasor, step);
    }
}

// In place, natural order in and out, forward. The size is a power of two.
void fft(std::vector<Cd>& x) {
    const std::size_t n = x.size();
    for (std::size_t i = 1, j = 0; i < n; ++i) {
        std::size_t bit = n >> 1U;
        for (; (j & bit) != 0; bit >>= 1U) {
            j ^= bit;
        }
        j ^= bit;
        if (i < j) {
            std::swap(x[i], x[j]);
        }
    }
    for (std::size_t half = 1; half < n; half *= 2) {
        const Cd step = std::polar(1.0, -std::numbers::pi / static_cast<double>(half));
        Cd w{1.0, 0.0};
        for (std::size_t k = 0; k < half; ++k) {
            for (std::size_t i = k; i < n; i += 2 * half) {
                const Cd odd = x[i + half];
                const Cd t{odd.real() * w.real() - odd.imag() * w.imag(),
                           odd.real() * w.imag() + odd.imag() * w.real()};
                x[i + half] = x[i] - t;
                x[i] += t;
            }
            w *= step;
        }
    }
}

[[nodiscard]] double median_of(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    const auto half = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), half, values.end());
    return *half;
}

// Solves the small Hermitian system in place: the inverse of m, n by n.
[[nodiscard]] std::vector<Cd> invert(std::vector<Cd> m, std::uint32_t n) {
    std::vector<Cd> out(static_cast<std::size_t>(n) * n);
    for (std::uint32_t i = 0; i < n; ++i) {
        out[i * n + i] = 1.0;
    }
    for (std::uint32_t c = 0; c < n; ++c) {
        std::uint32_t pivot = c;
        for (std::uint32_t r = c + 1; r < n; ++r) {
            if (std::abs(m[r * n + c]) > std::abs(m[pivot * n + c])) {
                pivot = r;
            }
        }
        if (std::abs(m[pivot * n + c]) < 1e-300) {
            continue;
        }
        for (std::uint32_t k = 0; k < n; ++k) {
            std::swap(m[pivot * n + k], m[c * n + k]);
            std::swap(out[pivot * n + k], out[c * n + k]);
        }
        const Cd scale = 1.0 / m[c * n + c];
        for (std::uint32_t k = 0; k < n; ++k) {
            m[c * n + k] *= scale;
            out[c * n + k] *= scale;
        }
        for (std::uint32_t r = 0; r < n; ++r) {
            const Cd f = m[r * n + c];
            if (r == c || f == Cd{}) {
                continue;
            }
            for (std::uint32_t k = 0; k < n; ++k) {
                m[r * n + k] -= f * m[c * n + k];
                out[r * n + k] -= f * out[c * n + k];
            }
        }
    }
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// The channel filter
// ---------------------------------------------------------------------------

std::uint32_t comb_hop(SampleRate rate, double spacing_hz) {
    if (rate <= 0 || !(spacing_hz > 0.0)) {
        return 0;
    }
    const auto fs = static_cast<double>(rate);
    if (fs < kFrameRateHz) {
        return 0;
    }
    auto hop = std::bit_floor(static_cast<std::uint32_t>(fs / kFrameRateHz));
    // A line's flat part must be clear of its neighbour's stop band. One
    // halving is allowed for closer lines; past that a channel is narrower
    // than the comb's own lines.
    for (int tries = 0; tries < 2; ++tries, hop *= 2) {
        if (spacing_hz >= (kPass + kStop) * fs / static_cast<double>(hop)) {
            return hop;
        }
    }
    return 0;
}

std::vector<std::uint32_t> comb_hops(SampleRate rate) {
    const std::uint32_t finest = comb_hop(rate, static_cast<double>(rate));
    return finest == 0 ? std::vector<std::uint32_t>{}
                       : std::vector<std::uint32_t>{finest, 2 * finest};
}

CombFilter design_comb_filter(std::uint32_t hop) {
    CombFilter out;
    out.hop = hop;
    const std::uint32_t taps = kCombFrameSpan * hop;
    std::vector<double> h(taps);
    const double cut = kCut / static_cast<double>(hop);
    double sum = 0.0;
    for (std::uint32_t m = 0; m < taps; ++m) {
        const double u = static_cast<double>(m) - 0.5 * static_cast<double>(taps - 1);
        const double r = 2.0 * static_cast<double>(m) / static_cast<double>(taps - 1) - 1.0;
        h[m] = std::sin(kTwoPi * cut * u) / (std::numbers::pi * u) *
               bessel_i0(kKaiserBeta * std::sqrt(std::max(0.0, 1.0 - r * r)));
        sum += h[m];
    }
    for (const double v : h) {
        out.analysis.push_back(static_cast<float>(v / sum));
        out.synthesis.push_back(static_cast<float>(v / sum * static_cast<double>(hop)));
    }
    return out;
}

// ---------------------------------------------------------------------------
// The factor model
// ---------------------------------------------------------------------------

void CombFactorModel::accumulate(std::span<const Complex32> x, std::uint32_t frames, float keep,
                                 float take) {
    const std::size_t n = lines_;
    // Frames by lines, parts apart, so the inner loop runs along memory.
    scratch_.resize(2 * n);
    float* re = scratch_.data();
    float* im = re + n;
    for (float& v : cov_re_) {
        v *= keep;
    }
    for (float& v : cov_im_) {
        v *= keep;
    }
    // The channels are sampled at over twice their width, so every second frame
    // says nearly all there is. With many lines, whose cost here is the square
    // of their number, fewer do: a memory of a second still holds thousands.
    const std::uint32_t every =
        std::min(std::max<std::uint32_t>(2U, static_cast<std::uint32_t>((n + 95U) / 96U)),
                 std::max(frames / 16U, 1U));
    const float scale = take / static_cast<float>((frames + every - 1U) / every);
    for (std::uint32_t j = 0; j < frames; j += every) {
        for (std::size_t i = 0; i < n; ++i) {
            re[i] = x[i * frames + j].real();
            im[i] = x[i * frames + j].imag();
        }
        for (std::size_t i = 0; i < n; ++i) {
            const float a = re[i] * scale;
            const float b = im[i] * scale;
            float* out_re = &cov_re_[i * n];
            float* out_im = &cov_im_[i * n];
            for (std::size_t k = 0; k <= i; ++k) {
                out_re[k] += a * re[k] + b * im[k];
                out_im[k] += b * re[k] - a * im[k];
            }
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        for (std::size_t k = 0; k < i; ++k) {
            cov_re_[k * n + i] = cov_re_[i * n + k];
            cov_im_[k * n + i] = -cov_im_[i * n + k];
        }
        cov_im_[i * n + i] = 0.0F;
    }
}

std::complex<double> CombFactorModel::covariance(std::uint32_t a, std::uint32_t b) const {
    const std::size_t at = static_cast<std::size_t>(a) * lines_ + b;
    return {static_cast<double>(cov_re_[at]), static_cast<double>(cov_im_[at])};
}

double CombFactorModel::shared_power(std::uint32_t line) const {
    double sum = 0.0;
    for (std::uint32_t r = 0; r < waveforms_; ++r) {
        sum += std::norm(loads_[line * waveforms_ + r]);
    }
    return sum;
}

void CombFactorModel::start(std::span<const Complex32> x, std::uint32_t lines,
                            std::uint32_t frames) {
    lines_ = lines;
    waveforms_ = std::clamp(lines / 4U, 1U, kCombWaveforms);
    const std::size_t n = lines_;
    cov_re_.assign(n * n, 0.0F);
    cov_im_.assign(n * n, 0.0F);
    accumulate(x, frames, 0.0F, 1.0F);

    // Where the search starts: the leading directions of the covariance with
    // every line scaled to unit power, so a strong station is one line among
    // many. Found by repeated multiplication, which the fit then corrects.
    std::vector<double> scale(n);
    for (std::size_t i = 0; i < n; ++i) {
        scale[i] = 1.0 / std::sqrt(std::max(static_cast<double>(cov_re_[i * n + i]), 1e-30));
    }
    const std::uint32_t w = waveforms_;
    std::vector<Cd> v(n * w);
    std::vector<Cd> next(n * w);
    std::uint32_t seed = 0x9E3779B9U;
    for (Cd& value : v) {
        const auto draw = [&seed] {
            seed ^= seed << 13U;
            seed ^= seed >> 17U;
            seed ^= seed << 5U;
            return static_cast<double>(seed) / 4294967296.0 - 0.5;
        };
        const double re = draw();
        value = Cd{re, draw()};
    }
    std::vector<double> strength(w, 0.0);
    for (int round = 0; round < 40; ++round) {
        for (std::size_t i = 0; i < n; ++i) {
            for (std::uint32_t r = 0; r < w; ++r) {
                Cd sum{};
                for (std::size_t k = 0; k < n; ++k) {
                    const double g = scale[i] * scale[k];
                    const double a = static_cast<double>(cov_re_[i * n + k]) * g;
                    const double b = static_cast<double>(cov_im_[i * n + k]) * g;
                    const Cd& t = v[k * w + r];
                    sum += Cd{a * t.real() - b * t.imag(), a * t.imag() + b * t.real()};
                }
                next[i * w + r] = sum;
            }
        }
        for (std::uint32_t r = 0; r < w; ++r) {
            for (std::uint32_t q = 0; q < r; ++q) {
                Cd dot{};
                for (std::size_t i = 0; i < n; ++i) {
                    dot += std::conj(next[i * w + q]) * next[i * w + r];
                }
                for (std::size_t i = 0; i < n; ++i) {
                    next[i * w + r] -= dot * next[i * w + q];
                }
            }
            double norm = 0.0;
            for (std::size_t i = 0; i < n; ++i) {
                norm += std::norm(next[i * w + r]);
            }
            strength[r] = std::sqrt(norm);
            for (std::size_t i = 0; i < n; ++i) {
                next[i * w + r] /= std::max(strength[r], 1e-30);
            }
        }
        std::swap(v, next);
    }
    loads_.assign(n * w, Cd{});
    own_.assign(n, 0.0);
    for (std::size_t i = 0; i < n; ++i) {
        const double power = static_cast<double>(cov_re_[i * n + i]);
        double shared = 0.0;
        for (std::uint32_t r = 0; r < w; ++r) {
            loads_[i * w + r] =
                v[i * w + r] * std::sqrt(std::max(strength[r] - 1.0, 0.01)) / scale[i];
            shared += std::norm(loads_[i * w + r]);
        }
        own_[i] = std::max({power - shared, 0.1 * power, 1e-30});
    }
    refit(60);
}

void CombFactorModel::update(std::span<const Complex32> x, std::uint32_t frames, float weight) {
    accumulate(x, frames, 1.0F - weight, weight);
    refit(1);
}

void CombFactorModel::refit(int rounds) {
    const std::size_t n = lines_;
    const std::uint32_t w = waveforms_;
    std::vector<Cd> gather(w * n);  // the posterior mean's weights
    std::vector<Cd> cross(n * w);   // covariance times their adjoint
    for (int round = 0; round < rounds; ++round) {
        std::vector<Cd> s(static_cast<std::size_t>(w) * w);
        for (std::uint32_t a = 0; a < w; ++a) {
            for (std::uint32_t b = 0; b < w; ++b) {
                Cd sum = a == b ? Cd{1.0} : Cd{};
                for (std::size_t i = 0; i < n; ++i) {
                    sum += std::conj(loads_[i * w + a]) * loads_[i * w + b] / own_[i];
                }
                s[a * w + b] = sum;
            }
        }
        const std::vector<Cd> g = invert(std::move(s), w);
        for (std::uint32_t a = 0; a < w; ++a) {
            for (std::size_t i = 0; i < n; ++i) {
                Cd sum{};
                for (std::uint32_t b = 0; b < w; ++b) {
                    sum += g[a * w + b] * std::conj(loads_[i * w + b]);
                }
                gather[a * n + i] = sum / own_[i];
            }
        }
        for (std::size_t i = 0; i < n; ++i) {
            const float* row_re = &cov_re_[i * n];
            const float* row_im = &cov_im_[i * n];
            for (std::uint32_t a = 0; a < w; ++a) {
                double re = 0.0;
                double im = 0.0;
                const Cd* at = &gather[a * n];
                for (std::size_t k = 0; k < n; ++k) {
                    const double c = row_re[k];
                    const double d = row_im[k];
                    // times the conjugate
                    re += c * at[k].real() + d * at[k].imag();
                    im += d * at[k].real() - c * at[k].imag();
                }
                cross[i * w + a] = {re, im};
            }
        }
        std::vector<Cd> q(static_cast<std::size_t>(w) * w);
        for (std::uint32_t a = 0; a < w; ++a) {
            for (std::uint32_t b = 0; b < w; ++b) {
                Cd sum = g[a * w + b];
                for (std::size_t i = 0; i < n; ++i) {
                    sum += gather[a * n + i] * cross[i * w + b];
                }
                q[a * w + b] = sum;
            }
        }
        const std::vector<Cd> qi = invert(std::move(q), w);
        for (std::size_t i = 0; i < n; ++i) {
            const double power = static_cast<double>(cov_re_[i * n + i]);
            double explained = 0.0;
            for (std::uint32_t a = 0; a < w; ++a) {
                Cd sum{};
                for (std::uint32_t b = 0; b < w; ++b) {
                    sum += cross[i * w + b] * qi[b * w + a];
                }
                loads_[i * w + a] = sum;
                explained += (sum * std::conj(cross[i * w + a])).real();
            }
            own_[i] = std::max({power - explained, 1e-3 * power, 1e-30});
        }
    }
}

CombWeights CombFactorModel::weights() const {
    const std::size_t n = lines_;
    const std::uint32_t w = waveforms_;
    CombWeights out;
    out.lines = lines_;
    out.waveforms = w;
    out.values.resize(2 * w * n + n);
    std::vector<Cd> s(static_cast<std::size_t>(w) * w);
    for (std::uint32_t a = 0; a < w; ++a) {
        for (std::uint32_t b = 0; b < w; ++b) {
            Cd sum = a == b ? Cd{1.0} : Cd{};
            for (std::size_t i = 0; i < n; ++i) {
                sum += std::conj(loads_[i * w + a]) * loads_[i * w + b] / own_[i];
            }
            s[a * w + b] = sum;
        }
    }
    for (std::uint32_t a = 0; a < w; ++a) {
        for (std::size_t i = 0; i < n; ++i) {
            out.values[a * n + i] = Complex32(std::conj(loads_[i * w + a]) / own_[i]);
        }
    }
    // The estimate of line i leaves its own channel out: its term comes off
    // the precision before the inverse, and its sample off the gathered sum.
    for (std::size_t i = 0; i < n; ++i) {
        std::vector<Cd> without = s;
        for (std::uint32_t a = 0; a < w; ++a) {
            for (std::uint32_t b = 0; b < w; ++b) {
                without[a * w + b] -=
                    std::conj(loads_[i * w + a]) * loads_[i * w + b] / own_[i];
            }
        }
        const std::vector<Cd> g = invert(std::move(without), w);
        Cd own{};
        for (std::uint32_t b = 0; b < w; ++b) {
            Cd sum{};
            for (std::uint32_t a = 0; a < w; ++a) {
                sum += loads_[i * w + a] * g[a * w + b];
            }
            out.values[w * n + i * w + b] = Complex32(sum);
            own += sum * std::conj(loads_[i * w + b]) / own_[i];
        }
        out.values[2 * w * n + i] = Complex32(static_cast<float>(own.real()), 0.0F);
    }
    return out;
}

std::optional<double> CombFactorModel::slipped(std::span<const Complex32> x,
                                               std::uint32_t frames) const {
    // Lines i + m and i move against each other by m times the slip, so the sum
    // over i of what is seen against what the model has, taken as a sequence in
    // m, turns at it.
    const std::size_t n = lines_;
    constexpr std::size_t kPoints = 4096;
    const std::uint32_t every = std::max(frames / 64U, 1U);
    std::vector<Cd> turning(kPoints);
    double most = 0.0;
    double whole = 0.0;  // what the comb the model has would come to
    const double looks = (frames + every - 1U) / every;
    for (std::size_t m = 1; m < std::min<std::size_t>(n, kPoints / 4); ++m) {
        Cd sum{};
        for (std::size_t i = 0; i + m < n; ++i) {
            const Complex32* a = &x[(i + m) * frames];
            const Complex32* b = &x[i * frames];
            Cd seen{};
            for (std::uint32_t j = 0; j < frames; j += every) {
                seen += times_conj(a[j], b[j]);
            }
            Cd held{};
            for (std::uint32_t r = 0; r < waveforms_; ++r) {
                held += times(loads_[(i + m) * waveforms_ + r],
                              std::conj(loads_[i * waveforms_ + r]));
            }
            sum += times(seen, std::conj(held)) / (own_[i] * own_[i + m]);
            whole += looks * std::norm(held) / (own_[i] * own_[i + m]);
        }
        turning[m] = sum;
        most += std::abs(sum);
    }
    const double still =
        std::accumulate(turning.begin(), turning.end(), 0.0,
                        [](double to, const Cd& v) { return to + v.real(); });
    fft(turning);
    const auto top = std::ranges::max_element(
        turning, [](const Cd& a, const Cd& b) { return a.real() < b.real(); });
    // A comb that has stopped leaves noise, which also peaks somewhere.
    if (top->real() < 0.6 * most || top->real() < 1.5 * still || top->real() < 0.4 * whole) {
        return std::nullopt;
    }
    return nearest(static_cast<double>(top - turning.begin()) / static_cast<double>(kPoints));
}

void CombFactorModel::predict(const CombWeights& weights, std::span<const Complex32> x,
                              std::uint32_t frames, std::span<Complex32> y) {
    const std::size_t n = weights.lines;
    const std::size_t w = weights.waveforms;
    std::vector<Complex32> shared(w * frames);
    const auto add = [frames](Complex32* to, const Complex32* from, Complex32 by) {
        const float a = by.real();
        const float b = by.imag();
        for (std::uint32_t j = 0; j < frames; ++j) {
            const float re = from[j].real();
            const float im = from[j].imag();
            to[j] += Complex32{a * re - b * im, a * im + b * re};
        }
    };
    for (std::size_t r = 0; r < w; ++r) {
        for (std::size_t i = 0; i < n; ++i) {
            add(&shared[r * frames], &x[i * frames], weights.values[r * n + i]);
        }
    }
    for (std::size_t i = 0; i < n; ++i) {
        std::fill_n(&y[i * frames], frames, Complex32{});
        for (std::size_t r = 0; r < w; ++r) {
            add(&y[i * frames], &shared[r * frames], weights.values[w * n + i * w + r]);
        }
        add(&y[i * frames], &x[i * frames], -weights.values[2 * w * n + i]);
    }
}

// ---------------------------------------------------------------------------
// Identity
// ---------------------------------------------------------------------------

namespace {

// Second differences of the comb's phase have a mean resultant of 0.92 to 1.00
// on every band recorded, 0.07 to 0.20 on the other grid at 590 and 600 MHz,
// and by chance R over n of them with odds exp(-n R^2). Stations' carriers on a
// channel raster are such a draw, and hold it for as long as they are on the
// air, so the odds have to be long: e^-12, one band in 160,000.
constexpr double kOrdered = 0.8;
constexpr double kOrderEvidence = 12.0;
// Two lines count towards that when this coherent.
constexpr double kCoherent = 0.1;
// How far the comb's middle may stand from its place. The recorded ones are
// within 25 Hz. The rest is room for what the tuner does not say: an R820T's
// synthesiser lands within one step of what was asked, 110 Hz at 340 MHz.
constexpr double kAnchorHz = 150.0;
constexpr double kSteady = 0.9;
constexpr double kCleanDb = 1.0;
// How fast the spacing of bare tones must be moving. Transmitters' carriers
// do not move in proportion to their place in a list, and a receiver whose
// crystal warms at 2 ppm a second moves a 15 kHz spacing by 0.03 Hz/s.
constexpr double kMovingHzPerS = 0.1;

}  // namespace

bool CombIdentity::harmonic() const {
    return ordered() && ((from_zero_hz >= 0.0 && from_zero_hz <= kAnchorHz) || image);
}
bool CombIdentity::ordered() const {
    return order >= kOrdered && order * order * order_count >= kOrderEvidence;
}
bool CombIdentity::bare() const {
    return steady >= kSteady && left_db <= kCleanDb &&
           std::abs(spacing_drift_hz_per_s) >= kMovingHzPerS;
}
bool CombIdentity::comb() const { return lines >= kCombMinLines && (harmonic() || bare()); }

// ---------------------------------------------------------------------------
// The canceller
// ---------------------------------------------------------------------------

struct CombCanceller::Grid {
    std::uint64_t id = 0;
    std::uint32_t slot = 0;
    std::uint32_t hop = 0;
    double offset_hz = 0.0;   // line 0, the one nearest the middle of the span
    double spacing_hz = 0.0;  // between lines, half the detected one or all of it
    std::int32_t k_lo = 0;
    std::uint32_t lines = 0;
    std::int32_t detected_every = 1;  // lines per detected spacing
    CombEstimate found;

    // The recording thread's oscillators.
    std::uint64_t next_frame = 0;
    std::uint32_t history = 0;
    double lead = 0.0;        // cycles a line over the nominal, at next_frame's sample
    double common = 0.0;      // cycles every line is ahead of the nominal
    bool started = false;

    // Written by the worker, read by both, under the canceller's lock.
    struct Told {
        std::shared_ptr<const CombWeights> weights;
        double at = 0.0;  // the frame the track below is stated at
        double lead = 0.0;
        double rate = 0.0;  // a frame
        double bend = 0.0;  // a frame, a frame
        double common_hz = 0.0;
        bool finished = false;  // let go: no comb, or no longer one
        bool refused = false;
        CombStatus status;
        double before = 0.0;
        double left = 0.0;
        double noise = 0.0;
        bool measured = false;
    } told;

    [[nodiscard]] std::int32_t furthest() const {
        return std::max(std::abs(k_lo), std::abs(k_lo + static_cast<std::int32_t>(lines) - 1));
    }
};

struct CombCanceller::Model {
    std::shared_ptr<Grid> grid;

    // Before the first fit: contiguous channels, one entry a block.
    std::vector<CombGridObservation> backlog;
    std::uint32_t backlog_frames = 0;
    std::uint64_t expected_frame = 0;

    bool fitted = false;
    bool judged = false;
    bool accepted = false;
    CombIdentity identity;
    CombFactorModel factors;
    // Each line against its prediction, on blocks the fit had not seen: the
    // running sums, within reach of the line, of <channel, prediction> and of
    // the prediction's power, and the channel's mean power a bin.
    std::vector<double> agreed;
    std::vector<double> foretold;
    std::vector<double> per_bin;
    // Seconds a line is left alone for, having come out no weaker.
    std::vector<double> held;
    double seconds = 0.0;
    double at = 0.0;
    double lead = 0.0;
    double rate = 0.0;
    double bend = 0.0;

    // Kept until the comb is judged: the predicted comb, line by line, and
    // each line's spectrum with it taken off.
    std::vector<std::vector<Complex32>> kept;

    // Mean advance a frame of the comb's waveforms, for its middle frequency.
    Cd advance{};
    double middle_hz = 0.0;    // where it stood when judged
    double common_hz = 0.0;
    double since_nudge = 0.0;

    // Per line, power within reach of the line before and after, and the
    // noise there. The status is read off the slow means. The quick ones
    // replace them when the comb falls away under them.
    struct Means {
        std::vector<double> before;
        std::vector<double> after;
        std::vector<double> noise;
        std::vector<double> foreign;  // share of what is left that is not the comb's

        void size(std::uint32_t lines) {
            for (auto* v : {&before, &after, &noise, &foreign}) {
                v->assign(lines, 0.0);
            }
        }
        void take(std::uint32_t line, double share, const std::array<double, 4>& now) {
            before[line] += share * (now[0] - before[line]);
            after[line] += share * (now[1] - after[line]);
            noise[line] += share * (now[2] - noise[line]);
            foreign[line] += share * (now[3] - foreign[line]);
        }
        [[nodiscard]] double standing() const {
            return std::accumulate(before.begin(), before.end(), 0.0) -
                   std::accumulate(noise.begin(), noise.end(), 0.0);
        }
    };
    Means slow;
    Means quick;
    double measured_seconds = 0.0;
    double poor_seconds = 0.0;
    std::uint32_t lines_down = 0;
};

CombCanceller::CombCanceller(SampleRate rate) : rate_(rate) {}
CombCanceller::~CombCanceller() = default;

std::uint32_t CombCanceller::most_frames(SampleRate rate, std::uint64_t block_samples) {
    const std::uint32_t hop = comb_hop(rate, static_cast<double>(rate));
    if (hop == 0) {
        return 0;
    }
    return static_cast<std::uint32_t>(block_samples / hop) + 2U + kCombFrameSpan * kCombGrids;
}

void CombCanceller::reset(std::optional<double> center_hz) {
    grids_.clear();
    turned_down_.clear();
    const std::scoped_lock held(lock_);
    live_.clear();
    queue_.clear();
    center_hz_ = center_hz;
}

namespace {

// The share of an estimate's lines that stand on a grid's.
[[nodiscard]] double overlap(const CombEstimate& estimate, double offset_hz, double spacing_hz) {
    if (!(spacing_hz > 0.0)) {
        return 0.0;
    }
    std::uint32_t on = 0;
    std::uint32_t of = 0;
    for (std::int32_t k = estimate.k_lo; k <= estimate.k_hi; ++k) {
        const double hz = estimate.offset_hz + static_cast<double>(k) * estimate.spacing_hz;
        on += std::abs(std::remainder(hz - offset_hz, spacing_hz)) < kSameChannelHz ? 1U : 0U;
        ++of;
    }
    return of == 0 ? 0.0 : static_cast<double>(on) / static_cast<double>(of);
}

}  // namespace

std::pair<double, double> CombCanceller::standing(const Grid& grid) const {
    const std::scoped_lock held(lock_);
    return {grid.offset_hz + grid.told.common_hz,
            grid.spacing_hz + grid.told.rate * static_cast<double>(rate_) /
                                  static_cast<double>(grid.hop)};
}

bool CombCanceller::held(const CombEstimate& estimate) const {
    return std::ranges::any_of(grids_, [&](const auto& grid) {
        const auto [offset_hz, spacing_hz] = standing(*grid);
        return overlap(estimate, offset_hz, spacing_hz) > 0.5;
    });
}

void CombCanceller::detected(std::span<const CombEstimate> estimates, SampleIndex now) {
    const auto fs = static_cast<double>(rate_);
    for (const CombEstimate& estimate : estimates) {
        if (grids_.size() >= kCombGrids) {
            return;
        }
        if (estimate.spur || estimate.line_count() < kCombMinLines ||
            estimate.curvature_hz != 0.0 || held(estimate)) {
            continue;
        }
        const bool refused = std::ranges::any_of(turned_down_, [&](const TurnedDown& t) {
            return now < t.until && overlap(estimate, t.offset_hz, t.spacing_hz) > 0.5;
        });
        if (refused) {
            continue;
        }
        auto grid = std::make_shared<Grid>();
        // Half the spacing is tried too, since every other line may be weak; not
        // for a copy of a comb held at this one.
        const bool copy = std::ranges::any_of(grids_, [&](const auto& other) {
            return std::abs(standing(*other).second - estimate.spacing_hz) < 1.0;
        });
        grid->detected_every =
            !copy && fs / (0.5 * estimate.spacing_hz) <= kHalvedLines ? 2 : 1;
        grid->spacing_hz = estimate.spacing_hz / grid->detected_every;
        grid->hop = comb_hop(rate_, grid->spacing_hz);
        if (grid->hop == 0 && grid->detected_every == 2) {
            grid->detected_every = 1;
            grid->spacing_hz = estimate.spacing_hz;
            grid->hop = comb_hop(rate_, grid->spacing_hz);
        }
        if (grid->hop == 0) {
            continue;
        }
        grid->id = next_id_++;
        while (std::ranges::any_of(grids_, [&](const auto& g) { return g->slot == grid->slot; })) {
            ++grid->slot;
        }
        grid->found = estimate;
        const double k0 = std::round(-estimate.offset_hz / estimate.spacing_hz);
        grid->offset_hz = estimate.offset_hz + k0 * estimate.spacing_hz;
        const double reach = 0.5 * fs - fs / static_cast<double>(grid->hop);
        const auto lo =
            static_cast<std::int32_t>(std::ceil((-reach - grid->offset_hz) / grid->spacing_hz));
        const auto hi =
            static_cast<std::int32_t>(std::floor((reach - grid->offset_hz) / grid->spacing_hz));
        if (hi - lo + 1 < static_cast<std::int32_t>(kCombMinLines)) {
            continue;
        }
        const auto most = static_cast<std::int32_t>(kCombGridLines);
        const std::int32_t count = std::min(hi - lo + 1, most);
        grid->k_lo = std::max(lo, -count / 2);
        if (grid->k_lo + count - 1 > hi) {
            grid->k_lo = hi - count + 1;
        }
        grid->lines = static_cast<std::uint32_t>(count);
        grid->told.status.lock = CombLock::kAcquiring;
        grid->told.status.comb = estimate;
        grids_.push_back(grid);
        const std::scoped_lock held(lock_);
        live_ = grids_;
    }
}

CombStagePlan CombCanceller::plan(SampleIndex from, SampleIndex end) {
    CombStagePlan out;
    const bool broken = from > cleaned_end_;
    cleaned_end_ = std::max(cleaned_end_, from);

    // Let go of what the worker has finished with.
    std::vector<Grid::Told> told;
    {
        const std::scoped_lock held(lock_);
        for (const auto& grid : grids_) {
            told.push_back(grid->told);
        }
    }
    for (std::size_t i = grids_.size(); i-- > 0;) {
        if (!told[i].finished) {
            continue;
        }
        if (told[i].refused) {
            const CombEstimate& e = grids_[i]->found;
            const auto known = std::ranges::find_if(turned_down_, [&](const TurnedDown& t) {
                return overlap(e, t.offset_hz, t.spacing_hz) > 0.5;
            });
            TurnedDown& entry =
                known != turned_down_.end() ? *known : turned_down_.emplace_back();
            entry.offset_hz = e.offset_hz;
            entry.spacing_hz = e.spacing_hz;
            entry.until = end + static_cast<SampleIndex>(
                                    kRefusedSeconds * static_cast<double>(rate_) *
                                    static_cast<double>(1U << std::min(entry.times,
                                                                       kRefusedDoublings)));
            ++entry.times;
            if (turned_down_.size() > 32) {
                turned_down_.erase(turned_down_.begin());
            }
        }
        grids_.erase(grids_.begin() + static_cast<std::ptrdiff_t>(i));
        told.erase(told.begin() + static_cast<std::ptrdiff_t>(i));
        const std::scoped_lock held(lock_);
        live_ = grids_;
    }

    const auto fs = static_cast<double>(rate_);
    const SampleIndex floor = cleaned_end_;
    SampleIndex ready = end;
    for (std::size_t i = 0; i < grids_.size(); ++i) {
        Grid& grid = *grids_[i];
        const Grid::Told& now = told[i];
        const auto hop = static_cast<SampleIndex>(grid.hop);
        const SampleIndex taps = hop * kCombFrameSpan;
        if (!grid.started || broken) {
            const std::uint64_t first = (floor + hop - 1) / hop;
            if (grid.started) {
                // The comb kept time across the hole.
                grid.lead += now.rate * static_cast<double>(first - grid.next_frame);
                grid.common += now.common_hz * static_cast<double>((first - grid.next_frame) * hop) / fs;
            }
            grid.next_frame = first;
            grid.history = 0;
            grid.started = true;
        }
        std::uint64_t last = ready >= taps ? (ready - taps) / hop + 1 : 0;
        last = std::min<std::uint64_t>(last, grid.next_frame + most_frames_);
        if (last > grid.next_frame) {
            CombGridPlan work;
            work.id = grid.id;
            work.slot = grid.slot;
            work.hop = grid.hop;
            work.first_frame = grid.next_frame;
            work.frames = static_cast<std::uint32_t>(last - grid.next_frame);

            // A frame's place in time is its filter's middle, half a span on.
            constexpr double kMiddle = 0.5 * kCombFrameSpan;
            const auto frames = static_cast<double>(work.frames);
            const auto expect = [&now](double frame) {
                const double t = frame - now.at;
                return now.lead + now.rate * t + 0.5 * now.bend * t * t;
            };
            double advance = 0.0;
            bool in_step = false;
            if (now.weights != nullptr) {
                const double here = static_cast<double>(work.first_frame) - kMiddle;
                const double off = nearest(expect(here) - grid.lead);
                const double target = grid.lead + off + expect(here + frames) - expect(here);
                advance = (target - grid.lead) / frames;
                in_step = std::abs(off) * static_cast<double>(grid.furthest()) < kInStepCycles;
            }
            work.lead = grid.lead + kMiddle * advance;
            work.lead_per_frame = advance;
            if (in_step) {
                work.weights = now.weights;
                work.history = grid.history;
                grid.history = std::min<std::uint32_t>(grid.history + work.frames,
                                                       kCombFrameSpan);
            } else {
                grid.history = 0;
            }

            const auto sample = static_cast<double>(work.first_frame * hop);
            const double line0 = turn(grid.offset_hz / fs * sample) + grid.common;
            const double each = turn(grid.spacing_hz / fs * sample) + grid.lead;
            const double line0_hz = grid.offset_hz + now.common_hz;
            const double each_hz = grid.spacing_hz + advance * fs / static_cast<double>(hop);
            work.tones.resize(grid.lines);
            for (std::uint32_t l = 0; l < grid.lines; ++l) {
                const auto k = static_cast<double>(grid.k_lo + static_cast<std::int32_t>(l));
                work.tones[l].phase0 = static_cast<std::uint32_t>(
                    static_cast<std::uint64_t>(turn(line0 + k * each) * 4294967296.0));
                work.tones[l].step = comb_step(line0_hz + k * each_hz, rate_);
            }
            grid.lead += advance * frames;
            grid.common = turn(grid.common + now.common_hz * frames * static_cast<double>(hop) / fs);
            grid.next_frame = last;
            out.grids.push_back(std::move(work));
        }
        ready = std::max<SampleIndex>(floor, std::min<SampleIndex>(ready, grid.next_frame * hop));
    }
    cleaned_end_ = std::max(cleaned_end_, ready);
    out.cleaned_end = cleaned_end_;
    return out;
}

void CombCanceller::observe(CombGridObservation observation) {
    const std::scoped_lock held(lock_);
    // A worker this far behind has lost the thread; it sees a hole.
    if (queue_.size() >= 256) {
        queue_.pop_front();
    }
    queue_.push_back(std::move(observation));
}

bool CombCanceller::work() {
    bool any = false;
    for (;;) {
        CombGridObservation next;
        std::shared_ptr<Grid> grid;
        {
            const std::scoped_lock held(lock_);
            std::erase_if(models_, [this](const auto& model) {
                return std::ranges::find(live_, model->grid) == live_.end();
            });
            if (queue_.empty()) {
                return any;
            }
            next = std::move(queue_.front());
            queue_.pop_front();
            const auto at = std::ranges::find_if(
                live_, [&](const auto& g) { return g->id == next.plan.id; });
            if (at == live_.end() || (*at)->told.finished) {
                continue;
            }
            grid = *at;
        }
        any = true;
        auto found = std::ranges::find_if(models_, [&](const auto& m) { return m->grid == grid; });
        if (found == models_.end()) {
            models_.push_back(std::make_unique<Model>());
            models_.back()->grid = grid;
            found = models_.end() - 1;
        }
        Model& model = **found;
        if (next.channels.size() !=
            static_cast<std::size_t>(grid->lines) * next.plan.frames) {
            continue;
        }
        const bool follows = model.expected_frame == next.plan.first_frame;
        model.expected_frame = next.plan.first_frame + next.plan.frames;
        if (!model.fitted) {
            if (!follows) {
                model.backlog.clear();
                model.backlog_frames = 0;
            }
            model.backlog_frames += next.plan.frames;
            model.backlog.push_back(std::move(next));
            const double frame_rate =
                static_cast<double>(rate_) / static_cast<double>(grid->hop);
            if (model.backlog_frames >= kListenSeconds * frame_rate) {
                acquire(model);
            }
            continue;
        }
        if (!follows && !model.accepted) {
            // The spectra kept for the judgement must be of one piece.
            for (auto& line : model.kept) {
                line.clear();
            }
        }
        track(model, next);
    }
}

// The first fit. The spacing is refined from the beat between lines ever
// further apart, since the beat of two lines of one comb is the same whatever
// waveform they carry, and the model is fitted over the same stretch.
void CombCanceller::acquire(Model& model) {
    Grid& grid = *model.grid;
    const std::uint32_t n = grid.lines;
    const std::uint32_t frames = model.backlog_frames;
    const double frame_rate = static_cast<double>(rate_) / static_cast<double>(grid.hop);
    const auto first = static_cast<double>(model.backlog.front().plan.first_frame);

    std::vector<Complex32> x(static_cast<std::size_t>(n) * frames);
    std::uint32_t at = 0;
    for (const CombGridObservation& block : model.backlog) {
        for (std::uint32_t i = 0; i < n; ++i) {
            std::copy_n(&block.channels[static_cast<std::size_t>(i) * block.plan.frames],
                        block.plan.frames, &x[static_cast<std::size_t>(i) * frames + at]);
        }
        at += block.plan.frames;
    }
    model.backlog.clear();
    model.backlog.shrink_to_fit();
    model.backlog_frames = 0;

    // Averages of sixteen frames are enough for beats of a few hertz.
    constexpr std::uint32_t kGather = 16;
    constexpr std::size_t kPoints = 1024;
    const std::uint32_t steps = std::min<std::uint32_t>(frames / kGather, kPoints / 2);
    const double step_rate = frame_rate / kGather;
    std::vector<double> scale(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        double power = 0.0;
        for (std::uint32_t j = 0; j < frames; ++j) {
            power += std::norm(x[static_cast<std::size_t>(i) * frames + j]);
        }
        scale[i] = 1.0 / std::max(power / frames, 1e-30);
    }
    double beat = 0.0;   // spacing error, Hz
    double drift = 0.0;  // Hz/s
    const auto search = [&](std::uint32_t lag, double reach_hz, double rate_hz,
                            double& peak_hz) -> std::pair<double, double> {
        std::vector<double> sum(kPoints);
        std::vector<Cd> work(kPoints);
        for (std::uint32_t i = 0; i + lag < n; ++i) {
            std::ranges::fill(work, Cd{});
            const Complex32* a = &x[static_cast<std::size_t>(i + lag) * frames];
            const Complex32* b = &x[static_cast<std::size_t>(i) * frames];
            const double weight = scale[i + lag] * scale[i];
            for (std::uint32_t s = 0; s < steps; ++s) {
                Cd mean{};
                for (std::uint32_t j = s * kGather; j < (s + 1) * kGather; ++j) {
                    mean += Cd(a[j]) * std::conj(Cd(b[j]));
                }
                const double t = (s + 0.5 - 0.5 * steps) / step_rate;
                const double cycles = lag * (beat * t + 0.5 * rate_hz * t * t);
                work[s] = mean * std::polar(1.0, -kTwoPi * cycles);
            }
            fft(work);
            for (std::size_t p = 0; p < kPoints; ++p) {
                sum[p] += std::norm(work[p]) * weight;
            }
        }
        const double bin = step_rate / static_cast<double>(kPoints);
        const auto reach = std::clamp<std::ptrdiff_t>(
            static_cast<std::ptrdiff_t>(reach_hz / bin), 2, kPoints / 2 - 2);
        const auto value = [&sum](std::ptrdiff_t p) {
            return sum[static_cast<std::size_t>(p) & (kPoints - 1)];
        };
        std::ptrdiff_t best = 0;
        for (std::ptrdiff_t p = -reach; p <= reach; ++p) {
            if (value(p) > value(best)) {
                best = p;
            }
        }
        const double l = value(best - 1);
        const double c = value(best);
        const double r = value(best + 1);
        const double curve = l - 2.0 * c + r;
        const double part = curve < 0.0 ? std::clamp(0.5 * (l - r) / curve, -0.5, 0.5) : 0.0;
        peak_hz = (static_cast<double>(best) + part) * bin;
        return {c, median_of(sum)};
    };

    // Two apart first: a supply's odd harmonics and its even ones are two
    // sets, and either may be missing.
    double peak = 0.0;
    const auto [height, usual] = search(2, 20.0, 0.0, peak);
    if (height < 4.0 * usual) {
        const std::scoped_lock held(lock_);
        grid.told.finished = true;
        grid.told.refused = true;
        return;
    }
    beat = peak / 2.0;
    std::uint32_t widest = 2;
    for (std::uint32_t lag = 4; lag <= std::min(32U, n / 3U); lag *= 2) {
        (void)search(lag, 4.0, 0.0, peak);
        beat += peak / lag;
        widest = lag;
    }
    if (widest >= 8) {
        double best = 0.0;
        double best_peak = 0.0;
        for (int r = -10; r <= 10; ++r) {
            const auto [c, unused] = search(widest, 3.0, 0.1 * r, peak);
            (void)unused;
            // Standing still is the rule; a drift has to earn its place.
            if (c > best * (r == 0 ? 1.0 : 1.02) || (r == 0 && c * 1.02 > best)) {
                best = c;
                best_peak = peak;
                drift = 0.1 * r;
            }
        }
        beat += best_peak / widest;
    }

    // Into the comb's own time.
    const double middle = 0.5 * static_cast<double>(frames);
    for (std::uint32_t i = 0; i < n; ++i) {
        const double k = grid.k_lo + static_cast<std::int32_t>(i);
        for (std::uint32_t j = 0; j < frames; ++j) {
            const double t = (j - middle) / frame_rate;
            const double cycles = k * (beat * t + 0.5 * drift * t * t);
            x[static_cast<std::size_t>(i) * frames + j] *=
                Complex32(std::polar(1.0, -kTwoPi * nearest(cycles)));
        }
    }
    model.factors.start(x, n, frames);
    model.fitted = true;
    model.seconds = frames / frame_rate;
    model.at = first + middle;
    model.lead = 0.0;
    model.rate = beat / frame_rate;
    model.bend = drift / (frame_rate * frame_rate);
    model.kept.assign(2UL * n, {});
    model.agreed.assign(n, 0.0);
    model.foretold.assign(n, 0.0);
    model.per_bin.assign(n, 0.0);
    model.held.assign(n, 0.0);
    model.slow.size(n);
    model.quick.size(n);
}

namespace {

// Power within reach of a line and the noise beside it, per bin, from Hann
// spectra of up to kSegment frames.
struct Spectrum {
    std::vector<double> window;
    double frame_rate = 0.0;
    double reach_hz = 0.0;
    std::uint32_t size = 0;
    std::vector<Cd> turns;             // e^{-2 pi i k / size}
    std::vector<std::uint32_t> order;  // bit reversal

    Spectrum(double rate, std::size_t frames)
        : frame_rate(rate),
          size(static_cast<std::uint32_t>(
              std::bit_floor(std::min<std::size_t>(frames, kSegment)))) {
        window.resize(size);
        for (std::uint32_t i = 0; i < size; ++i) {
            window[i] = 0.5 - 0.5 * std::cos(kTwoPi * (i + 0.5) / size);
        }
        turns.resize(size / 2);
        for (std::uint32_t k = 0; k < size / 2; ++k) {
            turns[k] = std::polar(1.0, -kTwoPi * k / size);
        }
        order.resize(size);
        for (std::uint32_t i = 1; i < size; ++i) {
            order[i] = (order[i / 2] / 2) | ((i & 1U) != 0 ? size / 2 : 0U);
        }
        reach_hz = std::min(1'500.0, 0.16 * rate);
    }

    // The windowed spectrum of `size` frames. Thousands of these are taken a
    // second, so the twiddles are kept.
    void transform(const Complex32* x, std::vector<Cd>& out) const {
        out.resize(size);
        for (std::uint32_t i = 0; i < size; ++i) {
            out[order[i]] = Cd(x[i]) * window[i];
        }
        for (std::uint32_t half = 1; half < size; half *= 2) {
            const std::uint32_t skip = size / (2 * half);
            for (std::uint32_t at = 0; at < size; at += 2 * half) {
                for (std::uint32_t k = 0; k < half; ++k) {
                    const Cd w = turns[static_cast<std::size_t>(k) * skip];
                    const Cd odd = out[at + half + k];
                    const Cd t{odd.real() * w.real() - odd.imag() * w.imag(),
                               odd.real() * w.imag() + odd.imag() * w.real()};
                    out[at + half + k] = out[at + k] - t;
                    out[at + k] += t;
                }
            }
        }
    }

    // Sum over the bins in reach, and the mean of a bin beside.
    [[nodiscard]] std::pair<double, double> read(std::span<const Complex32> x) const {
        double in = 0.0;
        double beside = 0.0;
        std::uint32_t in_bins = 0;
        std::uint32_t beside_bins = 0;
        std::vector<Cd> work(size);
        const std::size_t segments = x.size() / size;
        for (std::size_t s = 0; s < segments; ++s) {
            transform(&x[s * size], work);
            for (std::uint32_t p = 0; p < size; ++p) {
                const auto at = static_cast<std::int32_t>(p < size / 2 ? p : p - size);
                const double hz = std::abs(at * frame_rate / size);
                if (hz <= reach_hz) {
                    in += std::norm(work[p]);
                    ++in_bins;
                } else if (hz >= 1.1 * reach_hz && hz <= 0.22 * frame_rate) {
                    beside += std::norm(work[p]);
                    ++beside_bins;
                }
            }
        }
        if (in_bins == 0 || beside_bins == 0) {
            return {0.0, 0.0};
        }
        const auto per = static_cast<double>(segments);
        return {in / per, beside / beside_bins * (in_bins / per)};
    }

    struct Agreement {
        double together = 0.0;  // Re of the sum of a * conj(b)
        double foretold = 0.0;  // the sum of |b|^2
        double per_bin = 0.0;   // the mean of |a|^2
    };
    // Row a against its prediction b, over the bins in reach only, so what
    // stands beside a line says nothing about the line.
    [[nodiscard]] Agreement compare(const Complex32* a, const Complex32* b,
                                    std::size_t frames) const {
        Agreement out;
        std::uint32_t bins = 0;
        std::vector<Cd> one(size);
        std::vector<Cd> two(size);
        for (std::size_t s = 0; s + size <= frames; s += size) {
            transform(a + s, one);
            transform(b + s, two);
            for (std::uint32_t p = 0; p < size; ++p) {
                const auto at = static_cast<double>(p < size / 2 ? p : size - p);
                if (at * frame_rate / size <= reach_hz) {
                    out.together += one[p].real() * two[p].real() + one[p].imag() * two[p].imag();
                    out.foretold += std::norm(two[p]);
                    out.per_bin += std::norm(one[p]);
                    ++bins;
                }
            }
        }
        out.per_bin /= std::max(bins, 1U);
        return out;
    }
};

}  // namespace

void CombCanceller::track(Model& model, const CombGridObservation& observation) {
    Grid& grid = *model.grid;
    const CombGridPlan& plan = observation.plan;
    const std::uint32_t n = grid.lines;
    const std::uint32_t frames = plan.frames;
    const double frame_rate = static_cast<double>(rate_) / static_cast<double>(grid.hop);
    const double seconds = frames / frame_rate;

    if (plan.weights != nullptr) {
        measure(model, observation);
    } else if (model.accepted) {
        // The oscillators and the comb have parted, so nothing is taken out
        // and there is nothing to measure.
        model.poor_seconds += seconds;
        const std::scoped_lock held(lock_);
        grid.told.measured = false;
        grid.told.finished = model.poor_seconds > kLostSeconds;
    }

    // The channels in the comb's own time: what the oscillators lacked.
    const auto expect = [&model](double frame) {
        const double t = frame - model.at;
        return model.lead + model.rate * t + 0.5 * model.bend * t * t;
    };
    const auto start = static_cast<double>(plan.first_frame);
    const auto in_time = [&] {
        const double off0 = expect(start) - plan.lead;
        const double off1 = expect(start + frames) - plan.lead - plan.lead_per_frame * frames;
        std::vector<Complex32> out(observation.channels);
        for (std::uint32_t i = 0; i < n; ++i) {
            const double k = grid.k_lo + static_cast<std::int32_t>(i);
            const Cd phasor = std::polar(1.0, -kTwoPi * nearest(k * nearest(off0)));
            const Cd step = std::polar(1.0, -kTwoPi * k * (off1 - off0) / frames);
            turn(std::span(out).subspan(static_cast<std::size_t>(i) * frames, frames), phasor, step);
        }
        return out;
    };
    std::vector<Complex32> x = in_time();
    std::vector<Complex32> y(x.size());
    CombFactorModel::predict(model.factors.weights(), x, frames, y);

    // Each line against its prediction: the comb's spacing is off by what
    // turns with the line's number.
    const Spectrum spectrum(frame_rate, frames);
    const double keep = std::exp(-seconds / kMemorySeconds);
    std::vector<double> angle(n);
    std::vector<double> weight(n);
    Cd advance{};
    std::vector<Spectrum::Agreement> seen(n);
    const auto look = [&] {
        double together = 0.0;
        double foretold = 0.0;
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::size_t row = static_cast<std::size_t>(i) * frames;
            seen[i] = spectrum.compare(&x[row], &y[row], frames);
            together += seen[i].together / model.factors.own_power(i);
            foretold += seen[i].foretold / model.factors.own_power(i);
        }
        return foretold > 0.0 ? together / foretold : 1.0;
    };
    // Samples lost on the way in put every line out by its number times one
    // step. The loop below follows a drift and would take seconds over that,
    // teaching the model nonsense meanwhile.
    double agreement = look();
    if (agreement < kSlipped) {
        if (const auto slip = model.factors.slipped(x, frames); slip.has_value()) {
            model.lead += *slip;
            x = in_time();
            CombFactorModel::predict(model.factors.weights(), x, frames, y);
            agreement = look();
        }
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        const Complex32* a = &x[static_cast<std::size_t>(i) * frames];
        const Complex32* b = &y[static_cast<std::size_t>(i) * frames];
        Cd against{};
        Cd turned{};
        for (std::uint32_t j = 0; j < frames; ++j) {
            against += times_conj(a[j], b[j]);
            if (j > 0) {
                turned += times_conj(b[j], b[j - 1]);
            }
        }
        const double own = model.factors.own_power(i);
        model.agreed[i] = keep * model.agreed[i] + seen[i].together;
        model.foretold[i] = keep * model.foretold[i] + seen[i].foretold;
        model.per_bin[i] += (1.0 - keep) * (seen[i].per_bin - model.per_bin[i]);
        model.held[i] = std::max(0.0, model.held[i] - seconds);
        angle[i] = std::arg(against);
        weight[i] = std::abs(against) / std::sqrt(own);
        advance += turned / own;
    }
    // No line may steer: a station's beat is on one.
    const double most = 5.0 * median_of(weight);
    double sw = 0.0;
    double sk = 0.0;
    double skk = 0.0;
    double sa = 0.0;
    double ska = 0.0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const double w = most > 0.0 ? std::min(weight[i], most) : weight[i];
        const double k = grid.k_lo + static_cast<std::int32_t>(i);
        sw += w;
        sk += w * k;
        skk += w * k * k;
        sa += w * angle[i];
        ska += w * k * angle[i];
    }
    const double spread = sw * skk - sk * sk;
    // With next to nothing of the comb in the block there is nothing to steer by.
    const double error = spread > 0.0 && agreement > kSteers
                             ? (sw * ska - sk * sa) / spread / kTwoPi
                             : 0.0;

    const double now = start + 0.5 * frames;
    const double was = expect(now);
    const double t = now - model.at;
    model.rate += model.bend * t;
    model.lead = was + (1.0 - kFade * kFade * kFade) * error;
    model.rate += 1.5 * (1.0 - kFade * kFade) * (1.0 - kFade) * error / frames;
    model.bend += (1.0 - kFade) * (1.0 - kFade) * (1.0 - kFade) * error /
                  (static_cast<double>(frames) * frames);
    model.at = now;

    const double fixed = model.lead - was;
    for (std::uint32_t i = 0; i < n; ++i) {
        const double k = grid.k_lo + static_cast<std::int32_t>(i);
        turn(std::span(x).subspan(static_cast<std::size_t>(i) * frames, frames),
             std::polar(1.0, -kTwoPi * k * fixed), Cd{1.0, 0.0});
    }
    model.seconds += seconds;
    model.factors.update(x, frames,
                         static_cast<float>(seconds / std::min(model.seconds, kMemorySeconds)));

    // The middle of the comb's own spectrum, slowly followed, so a comb that
    // wanders for hours stays in the middle of its channels.
    const double follow = std::min(1.0, seconds / 2.0);
    model.advance += follow * (advance / std::max(std::abs(advance), 1e-300) - model.advance);
    model.since_nudge += seconds;
    if (model.accepted && model.since_nudge > 4.0) {
        const double hz = std::arg(model.advance) / kTwoPi * frame_rate - model.middle_hz;
        if (std::abs(hz) > 5.0) {
            model.common_hz += 0.5 * hz;
        }
        model.since_nudge = 0.0;
    }

    if (model.judged && !model.accepted) {
        decide(model);
        return;
    }
    if (!model.accepted) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const std::size_t row = static_cast<std::size_t>(i) * frames;
            for (std::uint32_t j = 0; j < frames; ++j) {
                model.kept[i].push_back(y[row + j]);
                model.kept[n + i].push_back(x[row + j] - y[row + j]);
            }
        }
        if (model.seconds >= kJudgeSeconds &&
            model.kept.front().size() >= static_cast<std::size_t>(frame_rate)) {
            judge(model);
        }
        return;
    }
    publish(model);
}

void CombCanceller::judge(Model& model) {
    Grid& grid = *model.grid;
    const std::uint32_t n = grid.lines;
    const double frame_rate = static_cast<double>(rate_) / static_cast<double>(grid.hop);
    CombIdentity id;

    std::vector<bool> carries(n);
    for (std::uint32_t i = 0; i < n; ++i) {
        carries[i] = model.factors.shared_power(i) > kCoherent * model.factors.own_power(i);
        id.lines += carries[i] ? 1U : 0U;
    }

    for (const std::uint32_t apart : {1U, 2U}) {
        std::vector<Cd> next(n);
        std::vector<bool> good(n);
        for (std::uint32_t i = 0; i + apart < n; ++i) {
            next[i] = model.factors.covariance(i + apart, i);
            const double power = std::sqrt(model.factors.covariance(i, i).real() *
                                           model.factors.covariance(i + apart, i + apart).real());
            good[i] = std::abs(next[i]) > kCoherent * power;
        }
        Cd sum{};
        std::uint32_t count = 0;
        for (std::uint32_t i = 0; i + 2 * apart < n; ++i) {
            if (good[i] && good[i + apart]) {
                const Cd d = next[i + apart] * std::conj(next[i]);
                sum += d / std::abs(d);
                ++count;
            }
        }
        if (count >= kCombMinLines && std::abs(sum) / count > id.order) {
            id.order = std::abs(sum) / count;
            id.order_count = count;
        }
    }

    // The comb's own spectrum, over every line.
    const std::size_t points = std::bit_floor(model.kept.front().size());
    std::vector<double> total(points);
    std::vector<Cd> work(points);
    std::vector<double> left;
    const Spectrum spectrum(frame_rate, kSegment);
    for (std::uint32_t i = 0; i < n; ++i) {
        if (!carries[i]) {
            continue;
        }
        for (std::size_t j = 0; j < points; ++j) {
            const double w = 0.5 - 0.5 * std::cos(kTwoPi * (static_cast<double>(j) + 0.5) /
                                                  static_cast<double>(points));
            work[j] = Cd(model.kept[i][j]) * w;
        }
        fft(work);
        for (std::size_t p = 0; p < points; ++p) {
            total[p] += std::norm(work[p]) / model.factors.own_power(i);
        }
        const auto [in, beside] = spectrum.read(model.kept[n + i]);
        left.push_back(beside > 0.0 ? to_db(in / beside) : 0.0);
    }
    id.left_db = median_of(left);
    const double all = std::accumulate(total.begin(), total.end(), 0.0);
    const auto top = static_cast<std::size_t>(std::ranges::max_element(total) - total.begin());
    double near_top = 0.0;
    const auto reach = std::max<std::ptrdiff_t>(
        2, std::lround(4.0 / frame_rate * static_cast<double>(points)));
    for (std::ptrdiff_t p = -reach; p <= reach; ++p) {
        near_top += total[(top + points + static_cast<std::size_t>(p + reach) -
                           static_cast<std::size_t>(reach)) %
                          points];
    }
    id.steady = all > 0.0 ? near_top / all : 0.0;

    model.middle_hz = std::arg(model.advance) / kTwoPi * frame_rate;
    std::optional<double> center;
    {
        const std::scoped_lock held(lock_);
        center = center_hz_;
    }
    if (center.has_value()) {
        const double spacing = grid.spacing_hz + model.rate * frame_rate;
        const double hz = *center + grid.offset_hz + model.middle_hz;
        id.from_zero_hz = std::abs(std::remainder(hz, spacing));
    }
    id.spacing_drift_hz_per_s =
        grid.detected_every * model.bend * frame_rate * frame_rate;

    model.kept.clear();
    model.kept.shrink_to_fit();
    model.identity = id;
    model.judged = true;
    decide(model);
}

// A receiver that lets a comb in twice shows its image with the same spacing,
// in order, and off the multiples by whatever clock it was folded about. The
// comb itself says which that is; nothing here needs to know the clock.
void CombCanceller::decide(Model& model) {
    Grid& grid = *model.grid;
    CombIdentity& id = model.identity;
    const auto spacing_of = [this](const Model& m) {
        return m.grid->spacing_hz +
               m.rate * static_cast<double>(rate_) / static_cast<double>(m.grid->hop);
    };
    bool others_open = false;
    for (const auto& other : models_) {
        if (other.get() == &model) {
            continue;
        }
        others_open = others_open || !other->judged;
        if (other->accepted && other->identity.harmonic()) {
            for (const double ratio : {0.5, 1.0, 2.0}) {
                id.image = id.image ||
                           std::abs(spacing_of(model) - ratio * spacing_of(*other)) <
                               kSameSpacingHz;
            }
        }
    }
    if (!id.comb() && id.ordered() && others_open && model.seconds < kWaitSeconds) {
        return;
    }
    model.accepted = id.comb();
    {
        const std::scoped_lock held(lock_);
        last_identity_ = id;
        if (!model.accepted) {
            grid.told.finished = true;
            grid.told.refused = true;
        }
    }
    if (model.accepted) {
        publish(model);
    }
}

// What the stage did to the block, on what it handed on.
void CombCanceller::measure(Model& model, const CombGridObservation& observation) {
    const Grid& grid = *model.grid;
    const std::uint32_t n = grid.lines;
    const std::uint32_t frames = observation.plan.frames;
    if (observation.powers.size() < n || frames < kFewestFrames) {
        return;
    }
    const CombWeights& weights = *observation.plan.weights;
    const double frame_rate = static_cast<double>(rate_) / static_cast<double>(grid.hop);
    const Spectrum spectrum(frame_rate, frames);
    std::vector<Complex32> y(observation.channels.size());
    CombFactorModel::predict(weights, observation.channels, frames, y);

    // The waveforms, to tell comb that is left from a station that was there.
    const std::uint32_t w = weights.waveforms;
    std::vector<Complex32> shared(static_cast<std::size_t>(w) * frames);
    for (std::uint32_t r = 0; r < w; ++r) {
        for (std::uint32_t i = 0; i < n; ++i) {
            const Complex32 by = weights.values[static_cast<std::size_t>(r) * n + i];
            for (std::uint32_t j = 0; j < frames; ++j) {
                const Complex32 v =
                    observation.channels[static_cast<std::size_t>(i) * frames + j];
                shared[static_cast<std::size_t>(r) * frames + j] +=
                    Complex32(by.real() * v.real() - by.imag() * v.imag(),
                              by.real() * v.imag() + by.imag() * v.real());
            }
        }
    }
    std::vector<Cd> gram(static_cast<std::size_t>(w) * w);
    for (std::uint32_t a = 0; a < w; ++a) {
        for (std::uint32_t b = 0; b < w; ++b) {
            for (std::uint32_t j = 0; j < frames; ++j) {
                gram[a * w + b] += times_conj(shared[static_cast<std::size_t>(a) * frames + j],
                                              shared[static_cast<std::size_t>(b) * frames + j]);
            }
        }
        gram[a * w + a] *= 1.0 + 1e-9;
    }
    const std::vector<Cd> solve = invert(std::move(gram), w);

    const double seconds = frames / frame_rate;
    model.measured_seconds += seconds;
    const double slowly = seconds / std::min(model.measured_seconds, 1.5);
    const double quickly = std::min(1.0, seconds / std::min(model.measured_seconds, 0.3));
    std::vector<Complex32> left(frames);
    for (std::uint32_t i = 0; i < n; ++i) {
        const std::size_t row = static_cast<std::size_t>(i) * frames;
        const bool taken = observation.powers[i].imag() < observation.powers[i].real();
        double power = 0.0;
        for (std::uint32_t j = 0; j < frames; ++j) {
            left[j] = observation.channels[row + j] - (taken ? y[row + j] : Complex32{});
            power += std::norm(left[j]);
        }
        std::array<Cd, kCombWaveforms> on{};
        for (std::uint32_t r = 0; r < w; ++r) {
            for (std::uint32_t j = 0; j < frames; ++j) {
                on[r] += times_conj(left[j], shared[static_cast<std::size_t>(r) * frames + j]);
            }
        }
        double like = 0.0;
        for (std::uint32_t a = 0; a < w; ++a) {
            for (std::uint32_t b = 0; b < w; ++b) {
                like += (on[a] * solve[a * w + b] * std::conj(on[b])).real();
            }
        }
        const auto [was, unused] =
            spectrum.read(std::span(observation.channels).subspan(row, frames));
        (void)unused;
        const auto [is, noise] = spectrum.read(left);
        const std::array<double, 4> now{was, is, noise,
                                        power > 0.0 ? 1.0 - like / power : 1.0};
        model.slow.take(i, slowly, now);
        model.quick.take(i, quickly, now);
        // The last word is the output's: a line that came out no weaker is let
        // be, whatever the model says of it.
        if (model.quick.after[i] > kNoWeaker * model.quick.before[i]) {
            model.held[i] = kHoldSeconds;
        }
    }
    if (model.quick.standing() < 0.25 * model.slow.standing()) {
        model.slow = model.quick;
    }

    double before_sum = 0.0;
    double left_sum = 0.0;
    double noise_sum = 0.0;
    std::uint32_t down = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        const double noise = model.slow.noise[i];
        const double stood = model.slow.before[i] - noise;
        const double stands = model.slow.after[i] - noise;
        // What is left and does not go with the comb is a signal on the line,
        // there before and rightly there after.
        if (stands > noise && model.slow.foreign[i] > 0.7) {
            continue;
        }
        // Nor can a line be read whose noise is some station's beside it.
        const std::uint32_t lo = i < 8 ? 0U : i - 8U;
        const std::uint32_t hi = std::min(n, i + 9U);
        if (noise > 2.0 * median_of({model.slow.noise.begin() + lo,
                                     model.slow.noise.begin() + hi})) {
            continue;
        }
        before_sum += stood;
        left_sum += stands;
        noise_sum += noise;
        down += stood > 0.2 * noise && stands < 0.3 * stood ? 1U : 0U;
    }
    model.lines_down = down;

    // Nothing worth taking, or not being taken: the comb has gone.
    const bool poor = down < kCombMinLines || left_sum > 0.5 * before_sum;
    model.poor_seconds = poor ? model.poor_seconds + seconds : 0.0;
    const bool lost = model.poor_seconds > kLostSeconds;

    const std::scoped_lock held(lock_);
    Grid::Told& told = model.grid->told;
    told.before = std::max(before_sum, 0.0);
    // The noise is known to a twentieth, and so is what stands on it.
    told.left = std::max(left_sum, 0.0) + 0.05 * noise_sum;
    told.noise = noise_sum;
    told.measured = model.measured_seconds > 0.5 && down > 0 && before_sum > 0.0;
    told.finished = lost;
}

void CombCanceller::publish(Model& model) {
    Grid& grid = *model.grid;
    CombWeights scaled = model.factors.weights();
    const auto supported = [&](std::uint32_t line) {
        const std::uint32_t across = std::min(kSupportLines + 1U, grid.lines);
        const std::uint32_t first =
            std::min(line - std::min(line, kSupportLines / 2U), grid.lines - across);
        double most = 0.0;
        double second = 0.0;
        for (std::uint32_t i = first; i < first + across; ++i) {
            if (i != line) {
                const double here = model.foretold[i];
                second = std::max(second, std::min(here, most));
                most = std::max(most, here);
            }
        }
        const bool at_end = line < kSupportLines / 2U || line + kSupportLines / 2U >= grid.lines;
        second *= at_end ? 2.0 : 1.0;
        if (model.foretold[line] <= kSupported * second) {
            return 1.0;
        }
        const double times = second > 0.0 ? model.foretold[line] / second : kUnsupported;
        return std::clamp((kUnsupported - times) / (kUnsupported - kSupported), 0.0, 1.0);
    };
    for (std::uint32_t i = 0; i < grid.lines; ++i) {
        // How much of its prediction a line was seen to hold, less twice what
        // that is uncertain by. A line under a strong station has loads that
        // are mostly the station's chance likeness to the waveforms, and would
        // be given a comb it does not have.
        double trust = 0.0;
        if (model.foretold[i] > 0.0 && model.held[i] <= 0.0) {
            // Neighbouring bins of a Hann spectrum are not independent.
            const double error = std::sqrt(0.75 * model.per_bin[i] / model.foretold[i]);
            trust = std::clamp(model.agreed[i] / model.foretold[i] - 2.0 * error, 0.0, 1.0);
        }
        trust *= supported(i);
        trust = trust < 0.2 ? 0.0 : trust;
        const std::size_t w = scaled.waveforms;
        const std::size_t n = grid.lines;
        for (std::size_t r = 0; r < w; ++r) {
            scaled.values[w * n + i * w + r] *= static_cast<float>(trust);
        }
        scaled.values[2 * w * n + i] *= static_cast<float>(trust);
    }
    auto weights = std::make_shared<const CombWeights>(std::move(scaled));
    const double frame_rate = static_cast<double>(rate_) / static_cast<double>(grid.hop);

    // Between the detected lines there may be none.
    std::uint32_t between = 0;
    for (std::uint32_t i = 0; i < grid.lines; ++i) {
        const std::int32_t k = grid.k_lo + static_cast<std::int32_t>(i);
        if (k % grid.detected_every != 0 &&
            model.factors.shared_power(i) > kCoherent * model.factors.own_power(i)) {
            ++between;
        }
    }
    const std::int32_t every = between >= kCombMinLines ? 1 : grid.detected_every;

    const std::scoped_lock held(lock_);
    Grid::Told& told = grid.told;
    told.weights = std::move(weights);
    told.at = model.at;
    told.lead = model.lead;
    told.rate = model.rate;
    told.bend = model.bend;
    told.common_hz = model.common_hz;
    CombEstimate& comb = told.status.comb;
    comb = grid.found;
    comb.offset_hz = grid.offset_hz + model.common_hz;
    comb.spacing_hz = every * (grid.spacing_hz + model.rate * frame_rate);
    comb.k_lo = grid.k_lo / every;
    comb.k_hi = (grid.k_lo + static_cast<std::int32_t>(grid.lines) - 1) / every;
    comb.ripple_hz = 0.0;
    comb.sideband_orders = 0;
    told.status.spacing_drift_hz_per_s =
        static_cast<float>(every * model.bend * frame_rate * frame_rate);
    told.status.lines_cancelled = model.lines_down;
    told.status.lock = told.measured ? CombLock::kLocked : CombLock::kAcquiring;
}

CombStatus CombCanceller::status() const {
    const std::scoped_lock held(lock_);
    CombStatus out;
    double before = 0.0;
    double left = 0.0;
    std::uint32_t lines = 0;
    double strongest = -1.0;
    for (const auto& grid : live_) {
        const Grid::Told& told = grid->told;
        if (told.finished) {
            continue;
        }
        if (told.status.lock == CombLock::kLocked) {
            before += told.before;
            left += told.left;
            lines += told.status.lines_cancelled;
            if (told.before > strongest) {
                strongest = told.before;
                out = told.status;
            }
        } else if (out.lock == CombLock::kIdle) {
            out = told.status;
        }
    }
    if (out.lock == CombLock::kLocked) {
        out.lines_cancelled = lines;
        out.suppression_db = static_cast<float>(to_db(before / std::max(left, 1e-30)));
    } else {
        out.lines_cancelled = 0;
    }
    return out;
}

bool CombCanceller::covers(double offset_hz) const {
    const std::scoped_lock held(lock_);
    return std::ranges::any_of(live_, [&](const auto& grid) {
        const Grid::Told& told = grid->told;
        const double spacing_hz = grid->spacing_hz + told.rate * static_cast<double>(rate_) /
                                                         static_cast<double>(grid->hop);
        return told.weights != nullptr && !told.finished &&
               std::abs(std::remainder(offset_hz - grid->offset_hz - told.common_hz,
                                       spacing_hz)) < kSameChannelHz;
    });
}

std::vector<CombEstimate> CombCanceller::active_estimates() const {
    std::vector<CombEstimate> out;
    for (const auto& grid : grids_) {
        CombEstimate estimate = grid->found;
        std::tie(estimate.offset_hz, estimate.spacing_hz) = standing(*grid);
        estimate.k_lo = grid->k_lo;
        estimate.k_hi = grid->k_lo + static_cast<std::int32_t>(grid->lines) - 1;
        out.push_back(estimate);
    }
    return out;
}

CombIdentity CombCanceller::last_identity() const {
    const std::scoped_lock held(lock_);
    return last_identity_;
}

}  // namespace revenant::dsp
