// Whether the audio on an analogue signal is somebody talking.
//
// characterise() names what carries a signal: AM, FM, one sideband. It does
// not say what the audio is, and its confidence does not either. A carrier
// with music on it, a data burst sent as tones over FM and an open squelch are
// all named correctly and none of them is a voice. This file demodulates the
// same complex baseband a probe collects and asks that second question. Auto
// voice (ui/models/voice_spawn.h) needs both answers.
//
// WHAT IT READS, over 40 ms frames every 10 ms of the 300 to 3000 Hz band:
//
//   Pitch glide. A voice's pitch moves all the time: over 40 ms it has nearly
//   always shifted by a fifth of a semitone or more, and nearly never by as
//   much as three semitones. A note, a tone or a hum holds still, and a pitch
//   track on noise, chords or data jumps. The pitch is the lag of the peak
//   of the autocorrelation of the analytic audio, whose magnitude does not
//   change when a sideband is tuned off by some hundred hertz, so SSB needs no
//   carrier recovery.
//   Pauses. The share of frames within a tenth of the way from the quietest
//   level to the loudest. Talk is full of them.
//   Syllables. The share of the envelope's movement that is between 2 and
//   8 Hz, where running speech has its peak (Houtgast and Steeneken, JASA
//   77(3), 1985).
//   Pitch spread, pitch roughness and held pitch, which count against it.
//
// THE CONFIDENCE is a logistic score over those six, zero outright when the
// audio never pauses, never changes timbre or is never voiced. The weights
// were fitted on recordings of 40 readers and five synthetic voices against
// 1000 pieces of music and the tones, tone sequences and data waveforms a
// receiver meets, each put through AM, NFM and SSB. No recording is in this
// tree. docs/detection.md, "Speech", has the measured rates and what the
// measurement leaves out.
//
// WHAT IT CANNOT DO. Singing and rap over a thin backing are voices and can
// score as one. Speech more than half buried in noise scores low, which is
// the direction to be wrong in.
//
// PURITY. A function of its arguments: no I/O, no clock, no state.
#pragma once

#include <cstdint>

#include "core/dsp/types.h"
#include "core/error.h"

namespace revenant::characterise {

// How to turn the extract into audio. None first, so a zero-filled probe
// request asks for no speech reading.
enum class SpeechDemod : std::uint8_t { None = 0, Am, Fm, Usb, Lsb };

// The confidence at which one reading counts as speech heard.
inline constexpr double kSpeechHeard = 0.8;

struct SpeechReading {
    // False when the extract was under a second or carried no audio at all.
    bool measured = false;

    // 0 to 1. See above.
    double confidence = 0.0;

    // What it was made of. Shares are of frames, 0 to 1.
    double glide = 0.0;
    double steady = 0.0;
    double quiet = 0.0;
    double syllabic = 0.0;
    double voiced = 0.0;
    double pitch_spread = 0.0;  // semitones, 10th to 90th percentile
    double rough = 0.0;         // semitones, mean bend of the pitch over 40 ms
    double timbre_db = 0.0;     // spread of the spectral shape
    double range_db = 0.0;      // loudest frames over quietest
};

// `extract` is complex baseband centred on the signal's occupied band, at a
// rate of 8000 S/s or more; `occupied_hz` is how wide the detector measured
// it. Refused for a rate below that and for SpeechDemod::None.
[[nodiscard]] Expected<SpeechReading> measure_speech(dsp::ConstComplexSpan extract,
                                                     dsp::SampleRate rate, SpeechDemod demod,
                                                     double occupied_hz);

}  // namespace revenant::characterise
