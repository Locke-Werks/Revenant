# The engine. No Qt anywhere in this tree, enforced by the headless preset and
# by the source scan in the root CMakeLists.
#
# dsp/synth holds the modulators, the wideband scene synthesizer and the
# channel simulator. They began under tools/siggen, as the handoff document's
# layout has them, and moved here when the synthetic source made them an engine
# component rather than a test instrument: core must not depend on tools, and
# the engine now opens a synthetic scene as an ordinary Source. tools/siggen is
# still the command-line tool, now a thin front end over these.

find_package(Threads REQUIRED)

# librtlsdr, GPL-2.0-or-later, which is why Revenant is GPL-3.0-or-later. See
# docs/clean-room.md: clean-room is still the default and this is the recorded
# exception, taken because the RTL2832U's datasheet specifies the USB
# transport and no raw IQ mode at all, so there was no document to implement
# against. docs/rtlsdr-provenance.md has the finding.
find_package(rtlsdr CONFIG REQUIRED)

# libhackrf, BSD-3-Clause, built from vcpkg-overlays/hackrf because the
# registry has no port. docs/hackrf-provenance.md has the pin.
find_package(hackrf CONFIG REQUIRED)

# libcodec2 1.2.0, LGPL-2.1, the vocoder alone from vcpkg-overlays/codec2: the
# linked exception docs/modes.md records under "Digital voice, collected".
find_package(codec2 CONFIG REQUIRED)

# characterise/ is the waveform characteriser: what a signal IS, without
# decoding it. It reads complex baseband rather than the power spectrum,
# because symbol rate, modulation order, tone structure and frame period are
# not in a magnitude spectrum at all, and it is a pure library over a span of
# samples with no engine seam of its own yet. core/characterise/characterise.h
# says why that is deliberate and what wiring it later will cost.
#
# The decoders. rds_bits.cpp is the RDS physical layer, subcarrier to bits;
# rds_groups.cpp is the block and group layer above it. imbe.cpp is the P25
# Phase 1 voice codec, decode side, channel bits to 8 kHz PCM.
#
# dv_phy.cpp, dv_codes.cpp, p25p1.cpp, dstar.cpp and tetra.cpp are the three
# digital voice physical layers and the machinery under them. dv_phy.cpp is
# the part with no standard in it: matched filtering, symbol timing recovery
# and sync correlation, which all three share and none of them owns.
# dv_codes.cpp is the error control codes the three standards specify, each
# citing its clause. The three mode files then contain their standards and
# little else, which is what makes them checkable against those standards.
#
# p25_tsbk.cpp is P25's trunking control channel above p25p1.cpp's framing:
# the Trunking Signaling Blocks of TIA-102.AABB-B and the messages of
# TIA-102.AABC-B that say what a site is and what calls it is carrying.
#
# D-STAR and TETRA stop at the bits. P25 goes through to audio: p25p1.cpp
# cuts the IMBE frames out of each LDU and hands them to imbe.cpp. D-STAR's
# voice is AMBE with no published algorithm, and TETRA's is ACELP and
# unimplemented. docs/modes.md has the scope and the reasoning.
#
# dmr.cpp and dmr_codes.cpp are the fourth, DMR's framing and metadata from
# ETSI TS 102 361-1 and -2, with its Annex B codes in a file of their own
# because they are more than the other three standards' together. It shares
# dv_phy.cpp's discriminator and filter and not its symbol timing, because a
# TDMA burst carries its own; core/decode/dmr.h says why. Its voice is
# AMBE+2 and stops at the bits like D-STAR's.
#
# WHAT THE END OF THE PARAGRAPH ABOVE USED TO SAY: "including why DMR is
# absent from a list naming its three neighbours". DMR was excluded on
# 2026-09-21 over a live patent and put back in scope by the owner on
# 2026-09-23; docs/modes.md has both.
#
# vocoder.cpp is the voice-codec seam every implementation writes against. It
# carries no codec and not one frame size; core/decode/vocoder.h says why a
# constant here would have no citation to give. vocoder_plugin.cpp is the
# loader that turns a third-party DLL into one of those implementations, and
# decode/vocoder_abi.h is the C contract such a DLL implements.
# signal_decoder_plugin.cpp is the same kind of loader for a DLL that takes a
# receiver's wideband samples and gives back audio, programs and text;
# decode/signal_decoder_abi.h is its contract.
#
# plugin/ is the engine plugin ABI: plugin/engine_plugin_abi.h is the C
# contract, engine_plugin.cpp loads plugins and runs each on a thread of its
# own, and dll_scan.cpp is the folder handling it shares with the vocoder
# loader. The RPC server is what feeds them events and carries out their
# commands; core/plugin/engine_plugin.h says why that is the server's job.
#
# Both were behind an EXISTS guard while they landed on separate branches in
# the same session. Both have landed, and the guard is gone rather than left
# in place: it was configure-time only, so a file that went missing or got
# renamed would drop a whole decoder out of the library and configure clean,
# and the first sign of it would be a link error somewhere unrelated or,
# worse, nothing at all. A missing source is now a broken build, which is
# what it is.
# The machine-wide device lock, source/device_lock.h. Its own small library
# rather than a file in revenant_core so a tool that opens hardware without the
# engine, tools/devicespike, takes the same lock without linking Vulkan and the
# rest of the engine to get it. advapi32 carries the security descriptor calls.
add_library(revenant_device_lock STATIC
    source/device_lock.cpp
)
target_include_directories(revenant_device_lock PUBLIC "${CMAKE_SOURCE_DIR}")
target_link_libraries(revenant_device_lock PUBLIC Threads::Threads)
if(WIN32)
    target_link_libraries(revenant_device_lock PRIVATE advapi32)
endif()
revenant_apply_warnings(revenant_device_lock)

add_library(revenant_core STATIC
    capture/capture_source.cpp
    capture/catalog.cpp
    characterise/catalogue.cpp
    characterise/characterise.cpp
    characterise/cyclostationary.cpp
    characterise/periodicity.cpp
    characterise/speech.cpp
    characterise/tones.cpp
    characterise/transform.cpp
    decode/ais.cpp
    decode/ale_2g.cpp
    decode/vdl4.cpp
    decode/vdes.cpp
    decode/turbo.cpp
    decode/asterix_cat021.cpp
    decode/b2f.cpp
    decode/ccsds.cpp
    decode/mil110.cpp
    decode/mil110_rx.cpp
    decode/mil110c.cpp
    decode/atv.cpp
    decode/cospas_sarsat.cpp
    decode/ale_3g.cpp
    decode/mil_39tone.cpp
    decode/aprs.cpp
    decode/ax25.cpp
    decode/ble.cpp
    decode/bch.cpp
    decode/beidou_b1i.cpp
    decode/crc.cpp
    decode/dab.cpp
    decode/cvsd.cpp
    decode/cw.cpp
    decode/dmr.cpp
    decode/dsc.cpp
    decode/dsc_hf.cpp
    decode/dmr_codes.cpp
    decode/dpmr.cpp
    decode/dstar.cpp
    decode/dv_codes.cpp
    decode/fano.cpp
    decode/viterbi_stream.cpp
    decode/dvbs.cpp
    decode/wsjt_dsp.cpp
    decode/wsjt77.cpp
    decode/ft_ldpc.cpp
    decode/ft8.cpp
    decode/ft4.cpp
    decode/dect.cpp
    decode/mfsk16.cpp
    decode/dominoex.cpp
    decode/fsq.cpp
    decode/feld_hell.cpp
    decode/wsjt_slow.cpp
    decode/wspr.cpp
    decode/wsjt72.cpp
    decode/jt9.cpp
    decode/jt4.cpp
    decode/rs64.cpp
    decode/jt65.cpp
    decode/dv_phy.cpp
    decode/enocean.cpp
    decode/fs1016.cpp
    decode/drm.cpp
    decode/drm_rx.cpp
    decode/ermes.cpp
    decode/fsk.cpp
    decode/funcube.cpp
    decode/glonass_l1.cpp
    decode/gnss_acq.cpp
    decode/gps_lnav.cpp
    decode/gps_l1c.cpp
    decode/gps_cnav.cpp
    decode/gps_l1c_tables.cpp
    decode/fx25.cpp
    decode/g3ruh.cpp
    decode/il2p.cpp
    decode/lpc10.cpp
    decode/imbe.cpp
    decode/jpeg_baseline.cpp
    decode/navtex.cpp
    decode/ofdm.cpp
    decode/ldpc.cpp
    decode/opulent_voice.cpp
    decode/link11.cpp
    decode/m17.cpp
    decode/apt.cpp
    decode/hrpt.cpp
    decode/zwave.cpp
    decode/mfsk_demod.cpp
    decode/codec2_voice.cpp
    decode/p25_trunk.cpp
    decode/p25_tsbk.cpp
    decode/p25p1.cpp
    decode/pocsag.cpp
    decode/psk31.cpp
    decode/psk_demod.cpp
    decode/rds_bits.cpp
    decode/reed_solomon.cpp
    decode/rds_groups.cpp
    decode/rtty.cpp
    decode/sitor_a.cpp
    decode/sitor_b.cpp
    decode/sstv.cpp
    decode/wefax.cpp
    decode/tetra.cpp
    decode/tone_frontend.cpp
    decode/varicode.cpp
    decode/vocoder.cpp
    decode/vocoder_plugin.cpp
    decode/signal_decoder_plugin.cpp
    detect/detector.cpp
    detect/front_end.cpp
    detect/groups.cpp
    detect/hd_hybrid.cpp
    detect/label.cpp
    detect/refine.cpp
    detect/tier_two.cpp
    identify/identify.cpp
    plugin/dll_scan.cpp
    plugin/engine_plugin.cpp
    dsp/carrier_tracker.cpp
    dsp/comb_detect.cpp
    dsp/comb_kernels_reference.cpp
    dsp/comb_tracker.cpp
    dsp/comb_bank.cpp
    dsp/comb_shared.cpp
    dsp/comb_shared_reference.cpp
    dsp/comb_spectrum.cpp
    dsp/complex_ops.cpp
    dsp/convert.cpp
    dsp/front_end_correction.cpp
    dsp/front_end_correction_reference.cpp
    dsp/impulse_excision_reference.cpp
    dsp/noise_profile.cpp
    dsp/noise_reference.cpp
    dsp/pfb_branch_reference.cpp
    dsp/pfb_design.cpp
    dsp/pfb_fft_reference.cpp
    dsp/spectrum_levels_reference.cpp
    dsp/spectrum_reference.cpp
    dsp/vrx_reference.cpp
    dsp/synth/ais_mod.cpp
    dsp/synth/ale_2g_mod.cpp
    dsp/synth/vdl4_mod.cpp
    dsp/synth/b2f_encode.cpp
    dsp/synth/ccsds_mod.cpp
    dsp/synth/ble_mod.cpp
    dsp/synth/mil110_mod.cpp
    dsp/synth/atv_mod.cpp
    dsp/synth/vdes_mod.cpp
    dsp/synth/cospas_sarsat_mod.cpp
    dsp/synth/beidou_mod.cpp
    dsp/synth/ale_3g_mod.cpp
    dsp/synth/mil_39tone_mod.cpp
    dsp/synth/channel.cpp
    dsp/synth/cw_mod.cpp
    dsp/synth/dab_mod.cpp
    dsp/synth/dmr_mod.cpp
    dsp/synth/dpmr_mod.cpp
    dsp/synth/dsc_mod.cpp
    dsp/synth/dsc_hf_mod.cpp
    dsp/synth/dect_mod.cpp
    dsp/synth/dv_mod.cpp
    dsp/synth/enocean_mod.cpp
    dsp/synth/drm_mod.cpp
    dsp/synth/ermes_mod.cpp
    dsp/synth/fsk_mod.cpp
    dsp/synth/g3ruh_mod.cpp
    dsp/synth/funcube_mod.cpp
    dsp/synth/glonass_mod.cpp
    dsp/synth/gnss_mod.cpp
    dsp/synth/gps_lnav_mod.cpp
    dsp/synth/link11_mod.cpp
    dsp/synth/gps_l1c_mod.cpp
    dsp/synth/gps_cnav_mod.cpp
    dsp/synth/m17_mod.cpp
    dsp/synth/apt_mod.cpp
    dsp/synth/hrpt_mod.cpp
    dsp/synth/zwave_mod.cpp
    dsp/synth/mfsk_mod.cpp
    dsp/synth/mfsk16_mod.cpp
    dsp/synth/dominoex_mod.cpp
    dsp/synth/fsq_mod.cpp
    dsp/synth/feld_hell_mod.cpp
    dsp/synth/modulators.cpp
    dsp/synth/ofdm_mod.cpp
    dsp/synth/opulent_voice_mod.cpp
    dsp/synth/psk31_mod.cpp
    dsp/synth/psk_mod.cpp
    dsp/synth/dvbs_mod.cpp
    dsp/synth/ft8_mod.cpp
    dsp/synth/wsjt_slow_mod.cpp
    dsp/synth/rds_mod.cpp
    dsp/synth/sstv_mod.cpp
    dsp/synth/wefax_mod.cpp
    dsp/synth/sitor_a_mod.cpp
    dsp/synth/wfm_mod.cpp
    dsp/synth/wideband.cpp
    engine/audio_egress.cpp
    engine/audio_wasapi.cpp
    engine/comb_stage.cpp
    engine/device_ring.cpp
    engine/engine.cpp
    engine/graph.cpp
    engine/noise_stage.cpp
    engine/audio_spectrum.cpp
    # Constellation and eye tap (#17).
    engine/symbol_tap.cpp
    dsp/gardner.cpp
    engine/passband_notch.cpp
    engine/probe.cpp
    engine/scheduler.cpp
    engine/spectrum_scale.cpp
    engine/trunk_follower.cpp
    engine/timeshift.cpp
    engine/timeshift_replay.cpp
    engine/vrx_place.cpp
    engine/vrx_stage.cpp
    engine/wav_writer.cpp
    engine/wideband_tap.cpp
    gpu/buffer.cpp
    gpu/context.cpp
    gpu/kernel.cpp
    gpu/shaders.cpp
    gpu/vma_impl.cpp
    source/calibration.cpp
    source/capabilities.cpp
    source/clock_model.cpp
    source/corrected_source.cpp
    source/file_source.cpp
    source/hackrf_source.cpp
    source/json.cpp
    source/registry.cpp
    source/rtlsdr_source.cpp
    source/synthetic_source.cpp
    thread_role.cpp
)

target_include_directories(revenant_core PUBLIC "${CMAKE_SOURCE_DIR}")

target_link_libraries(revenant_core PUBLIC
    Vulkan::Vulkan
    GPUOpen::VulkanMemoryAllocator
    Threads::Threads
    revenant_device_lock
    lwdsp::lwdsp
)

# WIN32 only, because the Linux and macOS audio backends arrive later and
# engine/audio_wasapi.cpp compiles to a "not supported on this platform"
# failure there rather than dropping out of the build. ole32 carries COM and
# the PROPVARIANT helpers; avrt carries MMCSS, which is what gets the render
# thread scheduled as Pro Audio.
if(WIN32)
    target_link_libraries(revenant_core PRIVATE ole32 avrt)
endif()

# PRIVATE: rtl-sdr.h is included by source/rtlsdr_source.cpp and by nothing
# else, so nothing that links the engine has to see it. The generator
# expression is what the port's own usage file prescribes, because a static
# triplet exports rtlsdr::rtlsdr_static and a shared one exports
# rtlsdr::rtlsdr.
target_link_libraries(revenant_core PRIVATE
    $<IF:$<TARGET_EXISTS:rtlsdr::rtlsdr>,rtlsdr::rtlsdr,rtlsdr::rtlsdr_static>
)

# PRIVATE for the same reason: hackrf.h is source/hackrf_source.cpp's alone.
target_link_libraries(revenant_core PRIVATE HackRF::hackrf)

# PRIVATE: codec2.h is decode/codec2_voice.cpp's alone.
target_link_libraries(revenant_core PRIVATE codec2::codec2)

revenant_add_shaders(revenant_core
    TARGET_ENV vulkan1.3
    SHADERS
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/identity.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/cmul.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pfb_branch.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/pfb_fft.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spectrum.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/spectrum_levels.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/convert_cu8_cf32.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/convert_cs8_cf32.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/convert_cs16_cf32.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/convert_cs24_cf32.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/vrx_fine.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/vrx_demod.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/vrx_carrier.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/iq_moments.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/iq_correct.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/impulse_excise.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/noise_blank.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/noise_line.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/noise_spectral.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_project.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_gate.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_subtract.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_channels.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_waveforms.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_predict.comp"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/comb_resynth.comp"
)

revenant_apply_warnings(revenant_core)

# Applied to the whole engine, not only to the reference twins that strictly
# need it. An SDR engine has no business being built with fast math: a
# reassociated filter is a different filter. Making it explicit here means the
# setting is a decision on the record rather than a compiler default nobody
# checked.
revenant_apply_reference_fp(revenant_core)

# Speech to text, a library of its own; transcribe/CMakeLists.txt says why.
add_subdirectory(transcribe)

# The wire. Two libraries, and the comment in rpc/CMakeLists.txt says why.
add_subdirectory(rpc)

# Engine launch rules and the Job-object launcher, shared with the Qt client.
add_subdirectory(launch)

# The rolling capture. Added with target_sources rather than in the list above
# so each capture file is its own line at the end and the files arriving
# alongside it do not contend for one spot in the list. The recorder version
# is the one compile definition writer.cpp needs, for core:recorder.
target_sources(revenant_core PRIVATE capture/writer.cpp)
set_source_files_properties(capture/writer.cpp PROPERTIES
    COMPILE_DEFINITIONS "REVENANT_CAPTURE_RECORDER_VERSION=\"${REVENANT_VERSION}\"")

# The rolling capture's search and its offline index pass. target_sources
# rather than the list above, so the capture pieces landing in parallel each
# append a block here instead of editing one shared list.
target_sources(revenant_core PRIVATE
    capture/index.cpp
    capture/search.cpp
)
target_sources(revenant_core PRIVATE decode/ccsds_downlink.cpp dsp/synth/ccsds_downlink_mod.cpp decode/lrpt.cpp dsp/synth/lrpt_mod.cpp)
target_sources(revenant_core PRIVATE decode/ahrpt.cpp dsp/synth/ahrpt_mod.cpp)
target_sources(revenant_core PRIVATE decode/xrit.cpp dsp/synth/xrit_mod.cpp decode/gk2a_lrit.cpp dsp/synth/gk2a_lrit_mod.cpp)
target_sources(revenant_core PRIVATE decode/goes_hrit.cpp dsp/synth/goes_hrit_mod.cpp)
target_sources(revenant_core PRIVATE decode/dvbs2.cpp decode/dvbs2_tables.cpp decode/grb.cpp dsp/synth/grb_mod.cpp)
