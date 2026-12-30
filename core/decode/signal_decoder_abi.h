/* Revenant signal decoder plugin ABI, version 1.
 *
 * This header is the whole contract between Revenant and a signal decoder
 * plugin. It is standalone: it includes <stdint.h> and nothing else, it is
 * plain C, and it can be copied into a plugin project by somebody who has
 * never seen a Revenant checkout. If you are that person, this comment is the
 * brief.
 *
 * WHAT A SIGNAL DECODER PLUGIN IS FOR
 *
 * A broadcast can be wider than anything a receiver's demodulator hands out,
 * and carry several programs and their text beside the sound. A signal decoder
 * plugin is given the radio's complex samples around one receiver, at a width
 * and rate it asks for, and gives back audio, a list of programs to choose
 * from, and text.
 *
 * The other two plugin interfaces cannot carry that. An engine plugin
 * (core/plugin/engine_plugin_abi.h) never touches samples, and a vocoder
 * plugin (core/decode/vocoder_abi.h) takes one frame of voice bits.
 *
 * The interface names no broadcast system and no codec. The plugin declares
 * what it needs, and Revenant either can supply it or says why not.
 *
 * THE LIFE OF ONE DECODER
 *
 *   abi_version, describe      once, when the engine starts
 *   create                     when a person turns the decoder on for a
 *                              receiver
 *   process                    for every block of samples, and after each one:
 *     read_audio               until it hands over nothing
 *     get_status               once
 *     get_program, get_text    when get_status says they changed
 *   select_program             when a person picks one, between blocks
 *   destroy                    when the decoder is turned off, the receiver
 *                              goes, or the source closes
 *
 * THE SAMPLE RATE IS A FRACTION
 *
 * Revenant takes the samples from the radio's own stream and lowers the rate
 * by a whole number, so what it can offer is the source rate divided by 1, 2,
 * 3 and so on. That is often not a whole number of hertz, and it is almost
 * never the odd rate a particular decoder works at. So:
 *
 *   - describe states a range the plugin accepts and the rate it would like.
 *   - create says the exact rate chosen, as a numerator and a denominator.
 *   - a plugin that needs one exact rate resamples on its own side.
 *
 * The host chooses the lowest rate it can make at or above the preferred one
 * and inside the range, or failing that the highest one below it that is still
 * inside the range and carries the bandwidth. The rate never changes during
 * the life of a handle. When nothing fits, the host does not call create and
 * tells the operator which rate the radio would need.
 *
 * WHAT THE SAMPLES ARE
 *
 * Interleaved 32-bit floats, I then Q, with the receiver's tuned frequency at
 * 0 Hz and the spectrum the right way up: a signal above the tuned frequency
 * is at a positive frequency. The band from minus to plus half of
 * bandwidth_hz is flat and free of aliases. Outside it there may be a filter's
 * slope and whatever else is on the air. The scale is the radio's, with full
 * scale at 1.0; nothing has levelled it, so do not assume an amplitude.
 *
 * NOTHING OWNS ANYTHING ACROSS THE LINE
 *
 * Revenant's engine is built /MT and a plugin is very likely /MD, so the two
 * modules have two heaps, and a block allocated on one side and freed on the
 * other is a crash at free(). So the caller allocates throughout:
 *
 *   - The host hands over a buffer and a capacity. The plugin fills what fits
 *     and reports how much it wrote. It never returns memory.
 *   - Strings are fixed arrays inside caller-owned structs, or a caller-owned
 *     buffer with a capacity. Never a char* the plugin owns.
 *   - Samples and structs passed in are the host's and are valid only until
 *     the call returns. Copy what you keep.
 *   - The one pointer that does cross is the opaque handle from
 *     revenant_signal_decoder_create, which the host gives straight back to
 *     revenant_signal_decoder_destroy. The plugin allocates it and frees it.
 *
 * Do not let a C++ exception escape any of these functions: unwinding into a
 * foreign runtime is undefined, and on Windows it usually ends the process
 * without a message.
 *
 * LICENCE, STATED RATHER THAN DECIDED
 *
 * Revenant is GPL-3.0-or-later and this file is part of it. Whether the
 * project offers this one header under a separate grant, so that a plugin
 * that is not itself GPL-3 can be built against it, is a decision nobody has
 * taken yet, and this header does not take it. Ask before shipping a closed
 * plugin built from this file. core/decode/vocoder_abi.h says the same, and a
 * grant given to one is meant to cover both.
 *
 * VERSIONING
 *
 * revenant_signal_decoder_abi_version is the first thing the host calls and
 * the first thing that can refuse. A plugin that answers with anything other
 * than the exact version the host was built against is not loaded, and the
 * host says so by name, by number and by file.
 *
 * struct_size is the second check, for a plugin built against an edited copy
 * of this header that still claims version 1. Every struct that crosses starts
 * with it, and the host fills it with its own sizeof in both directions,
 * including structs the plugin is to fill in. A plugin that sees a size other
 * than its own sizeof returns RV_SIGNAL_DECODER_ERR_ARGUMENT, or NULL from
 * create, and must not write to the struct. It leaves struct_size as it found
 * it.
 *
 * THREADING
 *
 * Each handle has a thread of its own in the host, and every call on that
 * handle is made there, from create to destroy. A plugin needs no locking for
 * per-handle state. Two handles may be in use on two threads at once, so
 * anything shared between handles is the plugin's to protect.
 * revenant_signal_decoder_abi_version and revenant_signal_decoder_describe may
 * be called from any thread and must be safe to call concurrently.
 *
 * Blocks wait for that thread in a bounded queue. A plugin slower than real
 * time cannot hold up the radio: blocks are dropped, and the next one it gets
 * carries RV_SIGNAL_DECODER_BLOCK_GAP. Nothing is called on a timer. A
 * receiver whose source has stopped is simply not called.
 */

#ifndef REVENANT_SIGNAL_DECODER_ABI_H
#define REVENANT_SIGNAL_DECODER_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The version this header describes. A plugin reports it from
 * revenant_signal_decoder_abi_version and the host compares for exact
 * equality. */
#define RV_SIGNAL_DECODER_ABI_VERSION 1u

/* Calling convention and export marking.
 *
 * A plugin defines RV_SIGNAL_DECODER_BUILDING_PLUGIN before including this
 * header. The host defines nothing: it resolves every entry point through
 * GetProcAddress. */
#if defined(_WIN32)
#  define RV_SIGNAL_DECODER_CALL __cdecl
#  if defined(RV_SIGNAL_DECODER_BUILDING_PLUGIN)
#    define RV_SIGNAL_DECODER_EXPORT __declspec(dllexport)
#  else
#    define RV_SIGNAL_DECODER_EXPORT
#  endif
#else
#  define RV_SIGNAL_DECODER_CALL
#  if defined(RV_SIGNAL_DECODER_BUILDING_PLUGIN)
#    define RV_SIGNAL_DECODER_EXPORT __attribute__((visibility("default")))
#  else
#    define RV_SIGNAL_DECODER_EXPORT
#  endif
#endif

/* Return codes. #defines and int32_t rather than an enum, whose size and
 * signedness are implementation defined in C.
 *
 * Zero is success, positive is a non-error outcome, negative is a failure. The
 * host turns the number into a sentence itself. A negative code it does not
 * recognise is reported as the raw number beside the plugin's filename. */
#define RV_SIGNAL_DECODER_OK               0
#define RV_SIGNAL_DECODER_NO_MORE          1    /* get_program: index is past the end */
#define RV_SIGNAL_DECODER_NOT_SET          2    /* get_text: the key is known and there is no text for it now */

#define RV_SIGNAL_DECODER_ERR_ARGUMENT    (-1)  /* a null pointer, or a struct_size the plugin does not accept */
#define RV_SIGNAL_DECODER_ERR_NO_PROGRAM  (-2)  /* select_program: no program has that id */
#define RV_SIGNAL_DECODER_ERR_UNSUPPORTED (-3)  /* the plugin does not provide what was asked for, an unknown text key included */
#define RV_SIGNAL_DECODER_ERR_INTERNAL    (-4)  /* the plugin broke; the host destroys the handle and says so */

/* Array sizes in bytes, terminators included. Every string is NUL-terminated
 * UTF-8. One that does not fit is cut by the plugin between two characters,
 * and still terminated. */
#define RV_SIGNAL_DECODER_NAME_CAPACITY    64
#define RV_SIGNAL_DECODER_VERSION_CAPACITY 32
#define RV_SIGNAL_DECODER_MODES_CAPACITY   64

/* The most programs the host asks about. Entries past it are never read. */
#define RV_SIGNAL_DECODER_MAX_PROGRAMS 32u

/* What the plugin is and what it needs. 208 bytes, no padding. */
typedef struct rv_signal_decoder_desc {
    uint32_t struct_size;

    /* The audio read_audio hands over: whole hertz from 8000 to 192000, and 1
     * or 2 channels. Fixed for every handle. The host resamples it to what the
     * receiver's listeners already have open. */
    uint32_t output_sample_rate;
    uint32_t output_channels;

    /* Must be zero. */
    uint32_t reserved0;

    /* The full width of clean spectrum needed, centred on the receiver's tuned
     * frequency, in hertz. The host does not run the decoder while part of it
     * falls outside what the radio is receiving. */
    double bandwidth_hz;

    /* The complex sample rates accepted, in samples a second, both ends
     * included, and the one that would suit best. min_sample_rate must be
     * above bandwidth_hz. A wide range is accepted by more radios: from r to
     * 2r always has a whole division of any source rate at or above r. */
    double min_sample_rate;
    double preferred_sample_rate;
    double max_sample_rate;

    /* For the operator and the log. */
    char name[RV_SIGNAL_DECODER_NAME_CAPACITY];
    char version[RV_SIGNAL_DECODER_VERSION_CAPACITY];

    /* The receiver modes this decoder can be turned on for, by Revenant's own
     * lower case names, separated by single spaces: "wfm", or "wfm nfm". The
     * names are raw, am, nfm, wfm, usb, lsb, dsb, cw and sam, and only modes
     * that make audio can be served, so raw cannot. A name the host does not
     * know is ignored. */
    char modes[RV_SIGNAL_DECODER_MODES_CAPACITY];
} rv_signal_decoder_desc;

/* What one decoder will be fed. 40 bytes, no padding. */
typedef struct rv_signal_decoder_config {
    uint32_t struct_size;

    /* No block is longer than this many frames. */
    uint32_t max_block_frames;

    /* The exact rate of the samples, rate_numerator / rate_denominator samples
     * a second, in lowest terms. The denominator is never zero, and is 1 when
     * the rate is a whole number. */
    uint64_t rate_numerator;
    uint64_t rate_denominator;

    /* The receiver's tuned frequency when the handle is made, absolute hertz.
     * Zero when the source does not know its own frequency, as some recordings
     * do not. */
    int64_t center_hz;

    /* Must be ignored by the plugin; zero in this version. */
    uint64_t reserved0;
} rv_signal_decoder_config;

/* Block flags.
 *
 * GAP: samples were lost between the last block and this one. The tuning is
 * the same and so is the station: keep the programs, the choice and the text,
 * and find the timing again.
 *
 * RETUNE: this block is from another frequency, and nothing carried over from
 * before it applies. Drop the lock, the held audio, the programs, the text and
 * the program choice. The program after a retune is the plugin's own default
 * until select_program is called.
 *
 * RETUNE without GAP is ordinary. Both together mean RETUNE. The first block
 * after create carries neither. A bit not named here is to be ignored. */
#define RV_SIGNAL_DECODER_BLOCK_GAP    0x1u
#define RV_SIGNAL_DECODER_BLOCK_RETUNE 0x2u

/* One block of samples. 48 bytes on a 64-bit build, no padding. */
typedef struct rv_signal_decoder_block {
    uint32_t struct_size;
    uint32_t flags;

    /* Complex samples in iq, never zero. iq holds twice as many floats. */
    uint32_t frame_count;

    /* Must be ignored by the plugin; zero in this version. */
    uint32_t reserved0;

    const float* iq;

    /* The index of the first frame, counted from create at the block rate. It
     * includes what was lost, so on a GAP it jumps by frames_lost. Across a
     * RETUNE it only goes forward and the size of the step means nothing. */
    uint64_t first_frame;

    /* With GAP, how many frames were lost. Zero otherwise. */
    uint64_t frames_lost;

    /* The frequency at 0 Hz in this block, as rv_signal_decoder_config's. */
    int64_t center_hz;
} rv_signal_decoder_block;

/* Status flags.
 *
 * LOCKED: the decoder has found the signal it is for.
 *
 * AUDIO: read_audio is handing over sound a person should hear. This is what
 * moves the listener from the receiver's analogue audio to the plugin's and
 * back: while it is clear, the analogue audio plays and whatever read_audio
 * hands over is dropped. Set it when the audio is good and clear it when it is
 * not. The host fades between the two, so there is no need to. A program that
 * is silent by intention still has AUDIO set. */
#define RV_SIGNAL_DECODER_STATUS_LOCKED 0x1u
#define RV_SIGNAL_DECODER_STATUS_AUDIO  0x2u

/* rv_signal_decoder_status::current_program when none is chosen. */
#define RV_SIGNAL_DECODER_NO_PROGRAM 0xFFFFFFFFu

/* How a decoder is doing. 32 bytes, no padding. */
typedef struct rv_signal_decoder_status {
    uint32_t struct_size;

    /* RV_SIGNAL_DECODER_STATUS_* bits. */
    uint32_t flags;

    /* How good the signal is, 0 for useless to 1 for as good as it gets, on
     * whatever measure the plugin has. Negative when it has none to give. */
    float quality;

    /* The id of the program being decoded, or RV_SIGNAL_DECODER_NO_PROGRAM. */
    uint32_t current_program;

    /* Counters the plugin raises when the program list, or any text, changes.
     * The host reads the list and the text only when they move, and always
     * once after create. A change of current program that changes the text
     * raises text_revision. */
    uint32_t program_revision;
    uint32_t text_revision;

    /* Must be zero. */
    uint32_t reserved0;
    uint32_t reserved1;
} rv_signal_decoder_status;

/* One program on offer. 80 bytes, no padding. */
typedef struct rv_signal_decoder_program {
    uint32_t struct_size;

    /* The plugin's own number for it: anything but
     * RV_SIGNAL_DECODER_NO_PROGRAM, unique in the list, and the same for the
     * same program for as long as the receiver stays tuned. */
    uint32_t id;

    /* Must be zero. */
    uint32_t reserved0;
    uint32_t reserved1;

    /* What a person picks it by. May be empty until the signal has said. */
    char name[RV_SIGNAL_DECODER_NAME_CAPACITY];
} rv_signal_decoder_program;

/* Text keys. An open registry of numbers: a plugin answers
 * RV_SIGNAL_DECODER_ERR_UNSUPPORTED for one it does not know.
 *
 * STATION and SLOGAN are the station's. TITLE, ARTIST, ALBUM and GENRE are the
 * current program's. MESSAGE is any other text the station is sending. STATUS
 * is the plugin's own line for the operator, such as what it is waiting for. */
#define RV_SIGNAL_DECODER_TEXT_STATION 1u
#define RV_SIGNAL_DECODER_TEXT_SLOGAN  2u
#define RV_SIGNAL_DECODER_TEXT_TITLE   3u
#define RV_SIGNAL_DECODER_TEXT_ARTIST  4u
#define RV_SIGNAL_DECODER_TEXT_ALBUM   5u
#define RV_SIGNAL_DECODER_TEXT_GENRE   6u
#define RV_SIGNAL_DECODER_TEXT_MESSAGE 7u
#define RV_SIGNAL_DECODER_TEXT_STATUS  8u

/* One decoder instance. Allocated and freed by the plugin; opaque to the
 * host. */
typedef struct rv_signal_decoder rv_signal_decoder;

/* The version of this ABI the plugin was built against. Called first, before
 * anything else in the module is touched. */
RV_SIGNAL_DECODER_EXPORT uint32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_abi_version(void);

/* Fill in everything in out_desc but struct_size. The host passes the rest
 * zeroed. The answer must be the same every time. Any return but
 * RV_SIGNAL_DECODER_OK refuses the plugin, and so does a rate range that is
 * empty or does not hold the preferred rate, a bandwidth that is not positive
 * or not below min_sample_rate, an output rate or channel count outside its
 * range, or an empty name. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_describe(rv_signal_decoder_desc* out_desc);

/* Open one decoder, or return NULL to decline. NULL carries no reason, and the
 * receiver keeps its analogue audio. */
RV_SIGNAL_DECODER_EXPORT rv_signal_decoder* RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_create(const rv_signal_decoder_config* config);

/* Take one block. The plugin may decode here or on threads of its own.
 *
 * A signal that does not decode is RV_SIGNAL_DECODER_OK with the lock clear,
 * not an error. A negative return ends this decoder: the host reports it,
 * calls destroy, and the receiver goes back to its analogue audio. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_process(rv_signal_decoder* self, const rv_signal_decoder_block* block);

/* Hand over decoded audio of the current program.
 *
 * out has room for capacity_frames frames, each output_channels floats,
 * interleaved left then right, in the range -1 to +1. The plugin writes the
 * oldest audio it holds, up to that many frames, sets *out_frames to the
 * number written, and keeps the rest for the next call. The host calls again
 * until *out_frames is less than capacity_frames.
 *
 * Audio comes in the order it was sent, at output_sample_rate on average.
 * Bursts are expected and the host evens them out, holding a second or two at
 * the most. On a failure the plugin sets *out_frames to 0. A count above
 * capacity_frames is a broken plugin and ends this decoder. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_read_audio(rv_signal_decoder* self,
                                   float* out,
                                   uint32_t capacity_frames,
                                   uint32_t* out_frames);

/* Fill in everything in out_status but struct_size. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_status(rv_signal_decoder* self, rv_signal_decoder_status* out_status);

/* The program at index 0, 1, 2 and so on, in the order to show them, until the
 * return is RV_SIGNAL_DECODER_NO_MORE. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_program(rv_signal_decoder* self,
                                    uint32_t index,
                                    rv_signal_decoder_program* out_program);

/* Decode the program with this id from now on. Held audio of the old program
 * must not be handed over after it. RV_SIGNAL_DECODER_ERR_NO_PROGRAM leaves
 * the current one playing. AUDIO may be cleared until the new one is ready. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_select_program(rv_signal_decoder* self, uint32_t program_id);

/* The text for one RV_SIGNAL_DECODER_TEXT_* key, as NUL-terminated UTF-8.
 *
 * capacity is the size of out in bytes, terminator included, and at least 1.
 * On RV_SIGNAL_DECODER_OK the plugin has written a terminated string, cut
 * between two characters if it did not fit. On anything else out is left
 * alone. */
RV_SIGNAL_DECODER_EXPORT int32_t RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_get_text(rv_signal_decoder* self,
                                 uint32_t key,
                                 char* out,
                                 uint32_t capacity);

/* Close one decoder. NULL is a no-op. Called exactly once per successful
 * create. Any thread the plugin started for this handle must have ended before
 * it returns, because the module may be unloaded straight after. */
RV_SIGNAL_DECODER_EXPORT void RV_SIGNAL_DECODER_CALL
revenant_signal_decoder_destroy(rv_signal_decoder* self);

/* Pointer types for the host's GetProcAddress, and for a plugin that wants to
 * check its own definitions against the contract. */
typedef uint32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_abi_version_fn)(void);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_describe_fn)(rv_signal_decoder_desc*);
typedef rv_signal_decoder* (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_create_fn)(
    const rv_signal_decoder_config*);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_process_fn)(
    rv_signal_decoder*, const rv_signal_decoder_block*);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_read_audio_fn)(
    rv_signal_decoder*, float*, uint32_t, uint32_t*);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_get_status_fn)(
    rv_signal_decoder*, rv_signal_decoder_status*);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_get_program_fn)(
    rv_signal_decoder*, uint32_t, rv_signal_decoder_program*);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_select_program_fn)(
    rv_signal_decoder*, uint32_t);
typedef int32_t (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_get_text_fn)(
    rv_signal_decoder*, uint32_t, char*, uint32_t);
typedef void (RV_SIGNAL_DECODER_CALL* rv_signal_decoder_destroy_fn)(rv_signal_decoder*);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif  /* REVENANT_SIGNAL_DECODER_ABI_H */
