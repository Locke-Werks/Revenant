// The compiled shader registry.
//
// Every kernel is compiled, validated and embedded at build time by
// cmake/CompileShaders.cmake. This is the only place the generated headers are
// included, so the SPIR-V words exist once in the binary rather than once per
// translation unit that dispatches a kernel.

#pragma once

#include <cstdint>
#include <span>

namespace revenant::gpu::shaders {

// Copy in to out. The plumbing check: proves data arrived before any kernel is
// asked whether its arithmetic is right.
[[nodiscard]] std::span<const std::uint32_t> identity();

// Element-wise complex multiply, decorated NoContraction throughout. Twin of
// revenant::dsp::reference_cmul.
[[nodiscard]] std::span<const std::uint32_t> cmul();

// Stage one of the channelizer: the polyphase branch filters. Writes branch r
// to FFT input slot (M - r) mod M, which is what lets stage two be an ordinary
// forward transform. Twin of revenant::dsp::reference_pfb_branches.
[[nodiscard]] std::span<const std::uint32_t> pfb_branch();

// Stage two: the M-point transform, with the output phase correction folded
// into the write. Twin of revenant::dsp::reference_pfb_fft.
[[nodiscard]] std::span<const std::uint32_t> pfb_fft();

// The full-span spectrum: a second-stage transform of each coarse channel's
// time series, central half kept, power in decibels out. Twin of
// revenant::dsp::reference_spectrum.
[[nodiscard]] std::span<const std::uint32_t> spectrum();

// A low and a high percentile of a spectrum frame, by histogram, so the
// display's colour map can follow the signal without the frame being scanned
// on the host. Twin of revenant::dsp::reference_spectrum_levels.
[[nodiscard]] std::span<const std::uint32_t> spectrum_levels();

// Native source formats widened into the ring's canonical Complex32.
//
// These run as part of the upload rather than on the host. An RTL-SDR delivers
// unsigned 8-bit pairs, and converting host-side would put a pass over every
// sample back on the CPU and quadruple what crosses the bus: at 20 MS/s that
// is 40 MB/s against 160. Twins in core/dsp/convert.h.
[[nodiscard]] std::span<const std::uint32_t> convert_cu8_cf32();
[[nodiscard]] std::span<const std::uint32_t> convert_cs8_cf32();
[[nodiscard]] std::span<const std::uint32_t> convert_cs16_cf32();

// 24-bit PCM, which HF recorders write. Three bytes a component do not divide
// a 32-bit word, so the kernel reads each sample from two words.
[[nodiscard]] std::span<const std::uint32_t> convert_cs24_cf32();

// The per-receiver fine stage: mix by the residual offset, filter, resample.
// Twin of revenant::dsp::reference_vrx_fine.
[[nodiscard]] std::span<const std::uint32_t> vrx_fine();

// The demodulators, one mode selected by a specialization constant so the
// branch folds away at pipeline creation. Twin of
// revenant::dsp::reference_vrx_demod.
[[nodiscard]] std::span<const std::uint32_t> vrx_demod();

// Carrier recovery for sam and dsb: a phase-locked or Costas loop walking one
// receiver's new fine samples in order and rotating them in place, with its
// state carried in a buffer. Twin of revenant::dsp::reference_vrx_carrier.
[[nodiscard]] std::span<const std::uint32_t> vrx_carrier();

// A zero-IF front end's DC offset and I/Q imbalance: the five moments of a
// block summed in fixed chunks, and the correction applied in place on the
// ring. Twins in core/dsp/front_end_correction.h.
[[nodiscard]] std::span<const std::uint32_t> iq_moments();
[[nodiscard]] std::span<const std::uint32_t> iq_correct();

// Span-wide impulse excision on the ring, in place, between the front-end
// correction and the channelizer: four passes selected by a specialization
// constant. Twins in core/dsp/impulse_excision.h.
[[nodiscard]] std::span<const std::uint32_t> impulse_excise();

// The three noise mitigation kernels, each off by default on a receiver.
// Twins in core/dsp/noise_reference.h: reference_blank_detect and
// reference_blank_apply, reference_line, reference_spectral.
[[nodiscard]] std::span<const std::uint32_t> noise_blank();
[[nodiscard]] std::span<const std::uint32_t> noise_line();
[[nodiscard]] std::span<const std::uint32_t> noise_spectral();

// Steady tone cancellation on the ring, for the spurs: the per-line,
// per-sub-block projections the host tracker reads, the check that a tone is
// still there, and the in-place subtraction of the synthesised tones. Twins in core/dsp/comb_cancel.h.
[[nodiscard]] std::span<const std::uint32_t> comb_project();
[[nodiscard]] std::span<const std::uint32_t> comb_gate();
[[nodiscard]] std::span<const std::uint32_t> comb_subtract();

// Comb cancellation on the ring: each line's narrow channel, the waveforms the
// lines share, each line predicted from the others and checked, and the
// prediction rebuilt and taken off in place. Twins in core/dsp/comb_shared.h.
[[nodiscard]] std::span<const std::uint32_t> comb_channels();
[[nodiscard]] std::span<const std::uint32_t> comb_waveforms();
[[nodiscard]] std::span<const std::uint32_t> comb_predict();
[[nodiscard]] std::span<const std::uint32_t> comb_resynth();

}  // namespace revenant::gpu::shaders
