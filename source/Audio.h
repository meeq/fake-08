#pragma once

#include "PicoRam.h"
#include "synth.h"
#include "fixedpoint.h"

#include <string>

#if defined(__N64__)
struct N64AudioRspOscillatorLane;
struct N64AudioRspOscillatorVariableLane;
#endif

#define MAX_SFX = 64
#define BYTES_PER_SFX = 68;

#define MAX_MUSIC = 64
#define BYTES_PER_MUSIC = 4;

//best info about sfx/music and differences between cart and memory that I've found
//https://github.com/dansanderson/picotool:
/*

MUSIC:
The music region consists of 256 bytes. The .p8 representation is one
line for each of 64 patterns, with a hex-encoded flags byte, a space,
and four hex-encoded one-byte sound numbers.
The flags are:
 1: begin pattern loop
 2: end pattern loop
 4: stop at end of pattern
The sound numbers represents four channels played simultaneously up to
the shortest pattern. The sounds are numbered 0 through 63
(0x00-0x3f). If a channel is silent for a song pattern, its number is
64 + the channel number (0x41, 0x42, 0x43, or 0x44).
The in-memory (and PNG) representation is slightly different from the
.p8 representation. Instead of storing the flags in a separate byte,
the flags are stored in the highest bit of the first three channels,
for a total of four bytes:
 chan1 & 128: stop at end of pattern
 chan2 & 128: end pattern loop
 chan3 & 128: begin pattern loop

SFX:
 The sound effects region consists of 4352 bytes. The .p8
representation is 64 lines of 168 hexadecimal digits (84 bytes).
Each line represents one sound effect/music pattern. The values are as follows:
 0    The editor mode: 0 for pitch mode, 1 for note entry mode.
 1    The note duration, in multiples of 1/128 second.
 2    Loop range start, as a note number (0-63).
 3    Loop range end, as a note number (0-63).
4-84  32 notes:
        0: pitch (0-63): c-0 to d#-5, chromatic scale
        1-high: waveform (0-F):
          0 sine, 1 triangle, 2 sawtooth, 3 long square, 4 short square,
          5 ringing, 6 noise, 7 ringing sine; 8-F are the custom instruments
          corresponding to sfx 0-7
        1-low: volume (0-7)
        2-high: effect (0-7):
          0 none, 1 slide, 2 vibrato, 3 drop, 4 fade_in, 5 fade_out,
          6 arp fast, 7 arp slow; arpeggio commands loop over groups of
          four notes at speed 2 (fast) and 4 (slow)
      One note uses five nibbles, so two notes use five bytes.
The RAM representation is different. Each pattern is 68 bytes, with
two bytes for each of 32 notes, one byte for the editor mode, one byte
for the speed, and two bytes for the loop range (start, end). Each
note is encoded in 16 bits, LSB first, like so:
  w2-w1-pppppp c-eee-vvv-w3
  eee: effect (0-7)
  vvv: volume (0-7)
  w3w2w1: waveform (0-7)
  pppppp: pitch (0-63) 
  c: if 1, waveform is a custom instrument corresponding to sfx 0-7;
    otherwise it's one of the eight built-in waveforms
(Considering waveform as a value from 0-15, c is w4.)

*/
//todo: make these memory compatible later, but for now, this representation
//is easier for me to wrap my mind araound

//this is also defined in audio? should probably consolidate

enum
{
    FX_NO_EFFECT = 0,
    FX_SLIDE =     1,
    FX_VIBRATO =   2,
    FX_DROP =      3,
    FX_FADE_IN =   4,
    FX_FADE_OUT =  5,
    FX_ARP_FAST =  6,
    FX_ARP_SLOW =  7,
};


// Fixed-point mirrors of the playback-state structs in PicoRam.h, used to
// drive a parallel fixed-point audio engine (an RSP-oracle path -- see
// fixedpoint.h) in lockstep with the existing float engine. State is fully
// duplicated here rather than only fixed-pointing the numeric fields,
// because the two engines' offset/time values drift independently near
// note/sfx boundaries (rounding differences shift exactly when an sfx is
// considered "ended"), so bookkeeping like `sfx`/`is_music`/`can_loop` can't
// safely be shared between them. damp1/damp2 filters ARE shared with the
// float sfxChannel though: z8::filter keeps float and fixed coefficients/
// history as separate fields on the same object (see filter.h), so reusing
// the existing float channel's filter instances for run_fixed() calls needs
// no duplication.
struct musicChannel_fixed {
    int16_t count = -1;
    int16_t pattern = -1;
    uint8_t mask = 0;
    fixed16_t volume_music = fixed16_from_float(0.5f);
    fixed16_t volume_sfx = fixed16_from_float(0.5f);
    fixed16_t fade_volume = 0;
    fixed16_t fade_volume_step = 0;
    fixed16_t offset = -FIXED16_ONE;
    fixed16_t length = 0;
};

// Memo for the note-invariant half of update_sfx_state_fixed. Everything a
// note contributes -- its key, frequency, volume, instrument, the SFX's
// advance rate, its loop range and its end condition -- holds still for as
// long as the *integer* part of the SFX offset does, which is at least 183
// samples. It was being re-derived for every channel of every sample, note
// data and all, and on N64 that made the state machine about half of an audio
// fill that was itself 65% of the frame.
//
// What is deliberately not memoized: the per-sample effects. Slide, vibrato,
// drop, fade in/out and both arpeggios all read the *fractional* part of the
// offset, so their outputs are supposed to change every sample; those notes
// still take the full path each time. Only `fx == FX_NO_EFFECT` gets the
// fully-precomputed phase step.
struct sfx_note_cache {
    // Identity of the note this was built for. A mismatch on any of these
    // rebuilds it.
    bool valid = false;
    int16_t sfx = -1;
    int note_id = -1;
    fixed16_t freq_factor = 0;
    fixed16_t length = 0;
    int32_t rate_denom = 0;
    bool half_rate = false;
    bool is_music = false;

    // Derived from the SFX as a whole.
    fixed16_t offset_per_second = 0;
    fixed16_t offset_per_frame = 0;
    fixed16_t loop_start = 0;
    fixed16_t loop_end = 0;
    fixed16_t loop_range = 0;
    bool has_end = false;
    fixed16_t end_time = 0;
    int speed = 1;

    // Derived from the note itself. base_freq is before the effect and before
    // the half-rate halving; freq/phi_step are the finished values when fx is
    // FX_NO_EFFECT. Arpeggios reuse those three otherwise-dead fields for
    // their rate multiplier, selected frequency, and next offset threshold.
    int fx = 0;
    uint8_t key = 0;
    uint8_t instrument = 0;
    uint8_t filters = 0;
    bool custom = false;
    fixed16_t base_freq = 0;
    fixed16_t base_volume = 0;
    fixed16_t freq = 0;
    fixed16_t phi_step = 0;
};

struct sfx_state_fixed {
    int16_t sfx = -1;
    fixed16_t offset = 0;
    fixed16_t time = 0;
    int8_t prev_key = 0;
    fixed16_t prev_vol = 0;
    sfx_note_cache note_cache;
};

struct sfxChannel_fixed {
    sfx_state_fixed main_sfx;
    sfx_state_fixed custom_sfx;

    int16_t sfx_music = -1;
    fixed16_t length = 0;
    bool can_loop = true;
    bool is_music = false;

    z8::fixed_synth_param last_synth;
    z8::fixed_synth_param fade_synth;
    fixed16_t fade = 0;
    uint8_t last_main_instrument = 0;
    uint8_t last_main_key = 0;

    // One portable delay line, not two. The float engine keeps a 366-entry and a
    // 732-entry ring, but both are fed the *same* value on every sample --
    // they differ only in how far back they read. A single 732-entry ring
    // serves both: the 732-sample tap is the entry about to be overwritten,
    // and the 366-sample tap is exactly half a lap ahead of it, since
    // 366*2 == 732.
    //
    // Worth doing for two reasons beyond halving the stores. The fixed
    // engine's delay lines were 17.6KB across four channels against the
    // VR4300's 8KB data cache, streaming through all of it every sample and
    // evicting the much smaller, much hotter filter and channel state in the
    // process; this brings that to 11.7KB.
    //
    // N64 does not allocate this CPU ring at all: its live implementation is
    // compiled out below and AudioRsp.cpp owns a separate interleaved ring in
    // the RSP's preferred layout. Keep the constants available on every
    // platform because that RSP storage uses them as its ABI dimensions.
    static constexpr int kReverbRingSize = 732;
    static constexpr int kReverbShortTap = 366;
#if !defined(__N64__)
    int reverb_index = 0;
    // Consecutive zero writes into the ring, capped at its size. Once a whole
    // lap is zero and the channel is idle, the hot loop can stop streaming
    // this 2.9KB buffer through the VR4300's 8KB D-cache.
    int reverb_silence = kReverbRingSize;
    fixed16_t reverb_ring[kReverbRingSize] = {};
#endif
};

struct audioState_fixed_t {
    musicChannel_fixed _musicChannel;
    sfxChannel_fixed _sfxChannels[4];
};

class Audio {
    PicoRam* _memory;
    audioState_t _audioState;
    audioState_fixed_t _audioStateFixed;
    bool _paused;

    void set_music_pattern(int pattern);
    void update_sfx_state(sfx_state& cur_sfx, z8::synth_param& new_synth,
                          float freq_factor, float length, bool is_music,
                          bool can_loop, bool half_rate, double inv_frames_per_second);
    float get_synth_sample(z8::synth_param& params);
    void launch_sfx(int16_t sfx, int16_t chan, float offset, float length, bool is_music);

    // Fixed-point mirrors of the above (the RSP-oracle path -- see
    // fixedpoint.h). rate_denom replaces the float path's
    // inv_frames_per_second: it's the plain-integer sample rate (22050, or
    // 44100 when the channel's half_rate bit is set) to divide by, rather
    // than a pre-computed Q16.16 reciprocal, which can't represent 1/22050
    // with enough precision (see fixed16_div_int in fixedpoint.h).
    void set_music_pattern_fixed(int pattern);
    bool update_sfx_state_fixed(sfx_state_fixed& cur_sfx, z8::fixed_synth_param& new_synth,
                                fixed16_t freq_factor, fixed16_t length, bool is_music,
                                bool can_loop, bool half_rate, int32_t rate_denom);
    bool advance_steady_sfx_fixed(sfx_state_fixed& cur_sfx,
                                  z8::fixed_synth_param& synth,
                                  bool can_loop);
#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
    bool advance_steady_sfx_run_fixed(sfx_state_fixed& cur_sfx,
                                      z8::fixed_synth_param& synth,
                                      bool can_loop, size_t samples);
    bool plan_steady_lane(int channel, size_t samples,
                          fixed16_t music_offset_step,
                          bool music_gain_changes,
                          fixed16_t music_master_gain,
                          fixed16_t sfx_master_gain,
                          N64AudioRspOscillatorLane& lane,
                          bool& rsp_eligible);
    bool plan_custom_steady_lane(int channel, size_t samples,
                                 fixed16_t music_offset_step,
                                 bool music_gain_changes,
                                 fixed16_t music_master_gain,
                                 fixed16_t sfx_master_gain,
                                 N64AudioRspOscillatorLane& lane,
                                 bool& rsp_eligible);
    bool plan_custom_effect_lane(int channel, size_t samples,
                                 fixed16_t music_offset_step,
                                 bool music_gain_changes,
                                 fixed16_t music_master_gain,
                                 fixed16_t sfx_master_gain,
                                 N64AudioRspOscillatorLane& lane,
                                 N64AudioRspOscillatorVariableLane& variable,
                                 bool& rsp_eligible);
#endif
    void rebuild_note_cache(sfx_state_fixed& cur_sfx, int note_id, bool note_in_range,
                            fixed16_t freq_factor, fixed16_t length, bool is_music,
                            bool half_rate, int32_t rate_denom);
    fixed16_t get_synth_sample_fixed(z8::fixed_synth_param& params,
                                     fixed16_t master_gain);
    void launch_sfx_fixed(int16_t sfx, int16_t chan, fixed16_t offset, fixed16_t length, bool is_music);

    public:
    Audio(PicoRam* memory);

    void resetAudioState();
    audioState_t* getAudioState();
    audioState_fixed_t* getAudioStateFixed();

    int api_sfx(int sfx, int channel, int offset, int length);
    void api_music(int pattern, int16_t fade_len, int16_t mask);

    int16_t getCurrentSfxId(int channel);
    int getCurrentNoteNumber(int channel);
    int16_t getCurrentMusic();
    int16_t getMusicPatternCount();
    int16_t getMusicTickCount();

    void FillAudioBuffer(void *audioBuffer,size_t offset, size_t size);
    void FillMonoAudioBuffer(void *audioBuffer,size_t offset, size_t size);
    // Fixed-point mirror of FillAudioBuffer, driven by the same trigger calls
    // (api_sfx/api_music) via _audioStateFixed. Exists so a test can diff its
    // output against FillAudioBuffer's (see test/audiotests.cpp) -- not
    // wired into any real playback path.
    void FillAudioBufferFixed(void *audioBuffer, size_t offset, size_t size);

    // Notify the fixed engine after guest-visible RAM writes. This only does
    // work for the SFX range and lets note memos survive across consecutive
    // catch-up fills while still observing poke/reload/memcpy edits exactly
    // at the next fill boundary.
    void notifyMemoryWrite(int address, size_t length);

    void setPaused(bool paused);
};
