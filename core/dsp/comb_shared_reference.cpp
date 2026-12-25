// The CPU twins of core/shaders/comb_channels.comp, comb_waveforms.comp,
// comb_predict.comp and comb_resynth.comp, bit for bit: the same products in
// the same order.

// This include must come first. It carries the pragma that disables
// floating-point contraction for the twins below.
#include "core/dsp/reference_fp.h"

#include "core/dsp/comb_shared.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <format>

#include "core/dsp/denormal_mode.h"

namespace revenant::dsp {

static_assert(kReferenceFpDisciplineApplied,
              "core/dsp/reference_fp.h must be included before anything else in a reference "
              "translation unit");

namespace {

constexpr std::uint32_t kTableShift = 32U - kCombTableLog2;
constexpr std::uint32_t kChunk = 64;  // comb_channels.comp's

[[nodiscard]] std::uint64_t size_of(std::uint32_t mask) {
    return static_cast<std::uint64_t>(mask) + 1U;
}
[[nodiscard]] std::size_t weight_count(const CombGridParams& p) {
    return (2UL * p.waveforms + 1UL) * p.lines;
}

}  // namespace

Status validate(const CombGridParams& p) {
    if (!std::has_single_bit(size_of(p.ring_mask)) || !std::has_single_bit(size_of(p.frame_mask))) {
        return fail("comb grid: the ring and frame masks must each be a power of two minus one");
    }
    if (p.lines == 0 || p.lines > kCombGridLines || p.waveforms > kCombWaveforms) {
        return fail(std::format("comb grid: {} lines and {} waveforms are outside [1, {}] and "
                                "[0, {}]",
                                p.lines, p.waveforms, kCombGridLines, kCombWaveforms));
    }
    if (p.hop_log2 > 20 || p.history > kCombFrameSpan) {
        return fail(std::format("comb grid: a hop of 2^{} or a history of {} is out of range",
                                p.hop_log2, p.history));
    }
    if (p.frames == 0 || p.frames + kCombFrameSpan > size_of(p.frame_mask) ||
        (static_cast<std::uint64_t>(p.frames + kCombFrameSpan) << p.hop_log2) >
            size_of(p.ring_mask)) {
        return fail(std::format("comb grid: {} frames do not fit the rings", p.frames));
    }
    return {};
}

namespace {

// The real and imaginary parts in turn, as std::complex lays them out. The inner
// loops below read them so: a build without inlining spends its time in the
// accessors otherwise.
const float* parts(ConstComplexSpan values) {
    return reinterpret_cast<const float*>(values.data());
}

}  // namespace

Status reference_comb_channels(const CombGridParams& params, ConstComplexSpan ring,
                               std::span<const CombTone> tones, ConstComplexSpan table,
                               ConstRealSpan analysis, ComplexSpan channels) {
    if (auto valid = validate(params); !valid) {
        return valid;
    }
    const std::uint32_t length = kCombFrameSpan << params.hop_log2;
    if (ring.size() < size_of(params.ring_mask) || tones.size() < params.lines ||
        table.size() != kCombTableSize || analysis.size() < length ||
        channels.size() < static_cast<std::size_t>(params.lines) * params.frames) {
        return fail("reference_comb_channels: a buffer is shorter than its parameters");
    }
    const ScopedDenormalFlush flush_denormals;
    const float* const samples = parts(ring);
    const float* const turns = parts(table);
    const float* const taps = analysis.data();
    for (std::uint32_t n = 0; n < params.lines; ++n) {
        const std::uint32_t step = tones[n].step;
        for (std::uint32_t j = 0; j < params.frames; ++j) {
            const std::uint32_t begin = j << params.hop_log2;
            const std::uint32_t phase0 = tones[n].phase0 + begin * tones[n].step;
            float total_re = 0.0F;
            float total_im = 0.0F;
            for (std::uint32_t c = 0; c < length; c += kChunk) {
                const std::uint32_t end = std::min(c + kChunk, length);
                float chunk_re = 0.0F;
                float chunk_im = 0.0F;
                for (std::uint32_t m = c; m < end; ++m) {
                    const std::size_t at =
                        2 * static_cast<std::size_t>((params.first + begin + m) & params.ring_mask);
                    const std::size_t turn =
                        2 * static_cast<std::size_t>((phase0 + m * step) >> kTableShift);
                    const float x_re = samples[at];
                    const float x_im = samples[at + 1];
                    const float t_re = turns[turn];
                    const float t_im = turns[turn + 1];
                    const float h = taps[m];
                    const float re = x_re * t_re + x_im * t_im;
                    const float im = x_im * t_re - x_re * t_im;
                    const float scaled_re = h * re;
                    const float scaled_im = h * im;
                    chunk_re = chunk_re + scaled_re;
                    chunk_im = chunk_im + scaled_im;
                }
                total_re = total_re + chunk_re;
                total_im = total_im + chunk_im;
            }
            channels[static_cast<std::size_t>(n) * params.frames + j] =
                Complex32{total_re, total_im};
        }
    }
    return {};
}

Status reference_comb_waveforms(const CombGridParams& params, ConstComplexSpan channels,
                                ConstComplexSpan weights, ComplexSpan shared) {
    if (auto valid = validate(params); !valid) {
        return valid;
    }
    if (channels.size() < static_cast<std::size_t>(params.lines) * params.frames ||
        weights.size() < weight_count(params) ||
        shared.size() < static_cast<std::size_t>(params.waveforms) * params.frames) {
        return fail("reference_comb_waveforms: a buffer is shorter than its parameters");
    }
    const ScopedDenormalFlush flush_denormals;
    for (std::uint32_t r = 0; r < params.waveforms; ++r) {
        for (std::uint32_t j = 0; j < params.frames; ++j) {
            float sum_re = 0.0F;
            float sum_im = 0.0F;
            for (std::uint32_t n = 0; n < params.lines; ++n) {
                const Complex32 w = weights[static_cast<std::size_t>(r) * params.lines + n];
                const Complex32 z = channels[static_cast<std::size_t>(n) * params.frames + j];
                const float re = w.real() * z.real() - w.imag() * z.imag();
                const float im = w.real() * z.imag() + w.imag() * z.real();
                sum_re = sum_re + re;
                sum_im = sum_im + im;
            }
            shared[static_cast<std::size_t>(r) * params.frames + j] = Complex32{sum_re, sum_im};
        }
    }
    return {};
}

Status reference_comb_predict(const CombGridParams& params, ConstComplexSpan channels,
                              ConstComplexSpan weights, ConstComplexSpan shared,
                              ComplexSpan predicted, ComplexSpan powers) {
    if (auto valid = validate(params); !valid) {
        return valid;
    }
    if (channels.size() < static_cast<std::size_t>(params.lines) * params.frames ||
        weights.size() < weight_count(params) ||
        shared.size() < static_cast<std::size_t>(params.waveforms) * params.frames ||
        predicted.size() < params.lines * size_of(params.frame_mask) ||
        powers.size() < params.lines) {
        return fail("reference_comb_predict: a buffer is shorter than its parameters");
    }
    const ScopedDenormalFlush flush_denormals;
    const std::size_t spread = static_cast<std::size_t>(params.waveforms) * params.lines;
    const auto predict = [&](std::uint32_t n, std::uint32_t j) {
        float re = 0.0F;
        float im = 0.0F;
        for (std::uint32_t r = 0; r < params.waveforms; ++r) {
            const Complex32 w = weights[spread + static_cast<std::size_t>(n) * params.waveforms + r];
            const Complex32 u = shared[static_cast<std::size_t>(r) * params.frames + j];
            const float a = w.real() * u.real() - w.imag() * u.imag();
            const float b = w.real() * u.imag() + w.imag() * u.real();
            re = re + a;
            im = im + b;
        }
        const float own = weights[2 * spread + n].real();
        const Complex32 z = channels[static_cast<std::size_t>(n) * params.frames + j];
        const float own_re = own * z.real();
        const float own_im = own * z.imag();
        return Complex32{re - own_re, im - own_im};
    };
    for (std::uint32_t n = 0; n < params.lines; ++n) {
        float before = 0.0F;
        float after = 0.0F;
        for (std::uint32_t j = 0; j < params.frames; ++j) {
            const Complex32 z = channels[static_cast<std::size_t>(n) * params.frames + j];
            const Complex32 y = predict(n, j);
            const float zz = z.real() * z.real() + z.imag() * z.imag();
            const float re = z.real() - y.real();
            const float im = z.imag() - y.imag();
            const float rr = re * re + im * im;
            before = before + zz;
            after = after + rr;
        }
        const bool lowers = after < before;
        for (std::uint32_t j = 0; j < params.frames; ++j) {
            const std::size_t slot = n * size_of(params.frame_mask) +
                                     ((params.frame_first + j) & params.frame_mask);
            predicted[slot] = lowers ? predict(n, j) : Complex32{};
        }
        powers[n] = Complex32{before, after};
    }
    return {};
}

Status reference_comb_resynth(const CombGridParams& params, ConstComplexSpan ring,
                              std::span<const CombTone> tones, ConstComplexSpan table,
                              ConstRealSpan synthesis, ConstComplexSpan predicted,
                              ComplexSpan cleaned) {
    if (auto valid = validate(params); !valid) {
        return valid;
    }
    if (ring.size() < size_of(params.ring_mask) || cleaned.size() < size_of(params.ring_mask) ||
        tones.size() < params.lines || table.size() != kCombTableSize ||
        synthesis.size() < (static_cast<std::size_t>(kCombFrameSpan) << params.hop_log2) ||
        predicted.size() < params.lines * size_of(params.frame_mask)) {
        return fail("reference_comb_resynth: a buffer is shorter than its parameters");
    }
    const ScopedDenormalFlush flush_denormals;
    const float* const held = parts(predicted);
    const float* const turns = parts(table);
    const float* const taps = synthesis.data();
    const CombTone* const tone = tones.data();
    for (std::uint32_t i = 0; i < (params.frames << params.hop_log2); ++i) {
        const std::uint32_t j = i >> params.hop_log2;
        const std::uint32_t o = i - (j << params.hop_log2);
        const std::uint32_t reach = std::min(kCombFrameSpan, j + params.history + 1U);
        float sum_re = 0.0F;
        float sum_im = 0.0F;
        for (std::uint32_t n = 0; n < params.lines; ++n) {
            const std::size_t row = n * size_of(params.frame_mask);
            float e_re = 0.0F;
            float e_im = 0.0F;
            for (std::uint32_t q = 0; q < reach; ++q) {
                const float g = taps[(q << params.hop_log2) + o];
                const std::size_t at =
                    2 * (row + ((params.frame_first + j - q) & params.frame_mask));
                const float a = g * held[at];
                const float b = g * held[at + 1];
                e_re = e_re + a;
                e_im = e_im + b;
            }
            const std::size_t turn =
                2 * static_cast<std::size_t>((tone[n].phase0 + i * tone[n].step) >> kTableShift);
            const float t_re = turns[turn];
            const float t_im = turns[turn + 1];
            const float re = e_re * t_re - e_im * t_im;
            const float im = e_re * t_im + e_im * t_re;
            sum_re = sum_re + re;
            sum_im = sum_im + im;
        }
        const std::uint32_t slot = (params.first + i) & params.ring_mask;
        const Complex32 x = ring[slot];
        cleaned[slot] = Complex32{x.real() - sum_re, x.imag() - sum_im};
    }
    return {};
}

}  // namespace revenant::dsp
