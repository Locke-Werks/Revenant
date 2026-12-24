#include "core/gpu/shaders.h"

// The generated headers declare a plain `const uint32_t name[]`, so cstdint has
// to be in scope before them. They are included here and nowhere else.
#include <cstdint>

#include "shaders/identity_comp.h"
#include "shaders/cmul_comp.h"
#include "shaders/pfb_branch_comp.h"
#include "shaders/pfb_fft_comp.h"
#include "shaders/spectrum_comp.h"
#include "shaders/spectrum_levels_comp.h"
#include "shaders/convert_cu8_cf32_comp.h"
#include "shaders/convert_cs8_cf32_comp.h"
#include "shaders/convert_cs16_cf32_comp.h"
#include "shaders/convert_cs24_cf32_comp.h"
#include "shaders/vrx_fine_comp.h"
#include "shaders/vrx_demod_comp.h"
#include "shaders/vrx_carrier_comp.h"
#include "shaders/iq_moments_comp.h"
#include "shaders/iq_correct_comp.h"
#include "shaders/impulse_excise_comp.h"
#include "shaders/noise_blank_comp.h"
#include "shaders/noise_line_comp.h"
#include "shaders/noise_spectral_comp.h"
#include "shaders/comb_project_comp.h"
#include "shaders/comb_gate_comp.h"
#include "shaders/comb_subtract_comp.h"
#include "shaders/comb_channels_comp.h"
#include "shaders/comb_waveforms_comp.h"
#include "shaders/comb_predict_comp.h"
#include "shaders/comb_resynth_comp.h"

namespace revenant::gpu::shaders {

std::span<const std::uint32_t> identity() {
    return std::span<const std::uint32_t>(identity_comp_spv, std::size(identity_comp_spv));
}

std::span<const std::uint32_t> cmul() {
    return std::span<const std::uint32_t>(cmul_comp_spv, std::size(cmul_comp_spv));
}

std::span<const std::uint32_t> pfb_branch() {
    return std::span<const std::uint32_t>(pfb_branch_comp_spv, std::size(pfb_branch_comp_spv));
}

std::span<const std::uint32_t> pfb_fft() {
    return std::span<const std::uint32_t>(pfb_fft_comp_spv, std::size(pfb_fft_comp_spv));
}

std::span<const std::uint32_t> spectrum() {
    return std::span<const std::uint32_t>(spectrum_comp_spv, std::size(spectrum_comp_spv));
}

std::span<const std::uint32_t> spectrum_levels() {
    return std::span<const std::uint32_t>(spectrum_levels_comp_spv,
                                          std::size(spectrum_levels_comp_spv));
}

std::span<const std::uint32_t> convert_cu8_cf32() {
    return std::span<const std::uint32_t>(convert_cu8_cf32_comp_spv,
                                          std::size(convert_cu8_cf32_comp_spv));
}

std::span<const std::uint32_t> convert_cs8_cf32() {
    return std::span<const std::uint32_t>(convert_cs8_cf32_comp_spv,
                                          std::size(convert_cs8_cf32_comp_spv));
}

std::span<const std::uint32_t> convert_cs16_cf32() {
    return std::span<const std::uint32_t>(convert_cs16_cf32_comp_spv,
                                          std::size(convert_cs16_cf32_comp_spv));
}

std::span<const std::uint32_t> convert_cs24_cf32() {
    return std::span<const std::uint32_t>(convert_cs24_cf32_comp_spv,
                                          std::size(convert_cs24_cf32_comp_spv));
}

std::span<const std::uint32_t> vrx_fine() {
    return std::span<const std::uint32_t>(vrx_fine_comp_spv, std::size(vrx_fine_comp_spv));
}

std::span<const std::uint32_t> vrx_demod() {
    return std::span<const std::uint32_t>(vrx_demod_comp_spv, std::size(vrx_demod_comp_spv));
}

std::span<const std::uint32_t> vrx_carrier() {
    return std::span<const std::uint32_t>(vrx_carrier_comp_spv, std::size(vrx_carrier_comp_spv));
}

std::span<const std::uint32_t> iq_moments() {
    return std::span<const std::uint32_t>(iq_moments_comp_spv, std::size(iq_moments_comp_spv));
}

std::span<const std::uint32_t> iq_correct() {
    return std::span<const std::uint32_t>(iq_correct_comp_spv, std::size(iq_correct_comp_spv));
}

std::span<const std::uint32_t> impulse_excise() {
    return std::span<const std::uint32_t>(impulse_excise_comp_spv,
                                          std::size(impulse_excise_comp_spv));
}

std::span<const std::uint32_t> noise_blank() {
    return std::span<const std::uint32_t>(noise_blank_comp_spv, std::size(noise_blank_comp_spv));
}

std::span<const std::uint32_t> noise_line() {
    return std::span<const std::uint32_t>(noise_line_comp_spv, std::size(noise_line_comp_spv));
}

std::span<const std::uint32_t> noise_spectral() {
    return std::span<const std::uint32_t>(noise_spectral_comp_spv,
                                          std::size(noise_spectral_comp_spv));
}

std::span<const std::uint32_t> comb_project() {
    return std::span<const std::uint32_t>(comb_project_comp_spv, std::size(comb_project_comp_spv));
}

std::span<const std::uint32_t> comb_gate() {
    return std::span<const std::uint32_t>(comb_gate_comp_spv, std::size(comb_gate_comp_spv));
}

std::span<const std::uint32_t> comb_subtract() {
    return std::span<const std::uint32_t>(comb_subtract_comp_spv,
                                          std::size(comb_subtract_comp_spv));
}

std::span<const std::uint32_t> comb_channels() {
    return std::span<const std::uint32_t>(comb_channels_comp_spv,
                                          std::size(comb_channels_comp_spv));
}

std::span<const std::uint32_t> comb_waveforms() {
    return std::span<const std::uint32_t>(comb_waveforms_comp_spv,
                                          std::size(comb_waveforms_comp_spv));
}

std::span<const std::uint32_t> comb_predict() {
    return std::span<const std::uint32_t>(comb_predict_comp_spv, std::size(comb_predict_comp_spv));
}

std::span<const std::uint32_t> comb_resynth() {
    return std::span<const std::uint32_t>(comb_resynth_comp_spv, std::size(comb_resynth_comp_spv));
}

}  // namespace revenant::gpu::shaders
