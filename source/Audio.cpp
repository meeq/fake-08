#include "Audio.h"
#include "synth.h"
#include "filter.h"
#include "hostVmShared.h"
#include "mathhelpers.h"

#include <cstdint>
#include <string>
#include <sstream>
#include <algorithm>
#include <cmath>
#include <float.h>
#include <cassert>

#if defined(__N64__)
#include <libdragon.h>
#if defined(FAKE08_AUDIO_ARESPROF)
#include <emux.h>
#endif
#include "../platform/n64/source/AudioRsp.h"

// Where the N64's audio budget actually goes. libdragon's profile.h puts
// FillAudioBufferFixed at ~65% of a whole frame (vm.cpp's kProfileAudio),
// which is far too large a share to apportion by reading the code -- the
// obvious suspect (the oscillator) turns out not to be the expensive one.
// These accumulators partition the per-sample inner loop into the four
// stages that could plausibly own it, so the RSP port targets whichever
// actually does.
//
// Sampled at 1-in-64 samples rather than continuously, because reading the
// COP0 count register is not free. An always-on version cost ~35% of the
// whole fill, and worse, it charged that unevenly: the state stage spans four
// of the nine clock reads per channel-sample and so absorbed four times the
// overhead, inflating precisely the number under investigation. Sampling cuts
// the perturbation to ~0.5% and leaves the per-stage averages intact, since
// the work is near-identical from one sample to the next. The sampling phase
// rotates per fill so it cannot lock onto a periodicity in the material.
namespace {
    struct AudioStageProfile {
        // `state` is the sum of the five st_* fields below; it is subdivided
        // because 71-76% of a fill lands in it and "the state machine" is not
        // an actionable answer. One mark per structural block of the channel
        // loop, so each names something that could be hoisted or cut.
        uint32_t st_music;   // music pattern advance + starting a music sfx
        uint32_t st_pre;     // new_synth carry-over + the half-rate decode
        uint32_t st_main;    // update_sfx_state_fixed for the channel's own sfx
        uint32_t st_custom;  // custom-instrument restart + its second update
        uint32_t st_fade;    // harsh-change detection and the fade ramp
        uint32_t st_fx;      // reverb/dampen decode and the hw fx registers
        // Diagnostics, only filled under FAKE08_AUDIO_DETAIL_PROBE.
        uint32_t warm;       // repeat calls of the state machine, caches hot
        uint32_t warmCalls;
        uint32_t mainActive; // in-situ st_main ticks for active calls only
        uint32_t mainActiveCalls;
        // st_fx is the largest single block on both reference carts and, like
        // `state` before it, "the fx block" is not an actionable answer. These
        // split it the same way: one field per structural piece.
        uint32_t px_harsh;   // harsh-change detection + the last_synth copy
        uint32_t px_decode;  // per-sample decode of the sfx filter byte
        uint32_t px_hwfx;    // the four hwState register reads and their tests
        uint32_t state;   // music/sfx state machine, note lookup, phase advance
        uint32_t synth;   // get_synth_sample_fixed (oscillator + detune + volume)
        uint32_t reverb;  // the two per-channel delay-line ring buffers
        uint32_t filter;  // filter::run_fixed (the two dampen biquads)
        uint32_t stage;   // transpose into the CPU->RSP handoff buffers
        uint32_t reverbOn;// sampled channel-samples with either reverb tap on
        uint32_t dampOn;  // sampled channel-samples with either dampen pass on
        uint32_t fadeOn;  // sampled channel-samples with an active fade
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        uint32_t synthInstrument[8]; // primary oscillator calls by instrument
        uint32_t synthDetune[8];     // second oscillator calls by instrument
        // Subset renderable by the current RSP waveform block: steady,
        // built-in, non-detuned voices. Noise/phaser and detuned voices need
        // state/phase support the block command does not carry yet.
        uint32_t rspEligible[8];
        uint32_t rspOrganPlain;
        uint32_t rspOrganBuzz;
        uint32_t rspEligibleSegments;
#endif
        uint32_t units;   // channel-samples actually profiled
        uint32_t calls;
    };
    AudioStageProfile s_audioStageProfile;
    bool s_audioStageSampling = false;
}
#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
namespace {
    constexpr size_t kRspWaveCacheSamples = 256;
    // Waveform-only values; gain and clamping remain in the CPU path so the
    // cache can survive volume/fade changes without changing semantics.
    alignas(16) fixed16_t s_rspWaveCache[4][kRspWaveCacheSamples];
    size_t s_rspWaveCachePos[4] = {};
    fixed16_t s_rspWaveCacheDphi[4] = {};
    uint8_t s_rspWaveCacheInstrument[4] = {};
    uint8_t s_rspWaveCacheFilters[4] = {};
    bool s_rspWaveCacheValid[4] = {};
    bool s_rspWavePrefetchPending[4] = {};
}
#endif
#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
namespace {
    uint32_t s_rspOscKernelChunks = 0;
    uint32_t s_rspOscKernelLanes = 0;
    uint32_t s_rspOscKernelSamples = 0;
    uint32_t s_cpuSteadyLanes = 0;
    uint32_t s_cpuSteadySamples = 0;
    uint32_t s_customSteadyLanes = 0;
    uint32_t s_customSteadySamples = 0;
    uint32_t s_customVariableLanes = 0;
    uint32_t s_customVariableSamples = 0;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    uint32_t s_customSteadyInstrument[8] = {};
    uint32_t s_customSpanReject[6] = {};
    uint32_t s_customOuterFx[8] = {};
    uint32_t s_customNestedFx[8] = {};
    uint32_t s_customFxInstrument[8] = {};
    uint32_t s_customShapeReject[6] = {};
    uint32_t s_customShapeInstrument[8] = {};
#endif
    uint32_t s_rspOscCandidateLanes = 0;
    uint32_t s_rspOscCandidateSamples = 0;
    uint32_t s_rspOscShortLanes = 0;
    uint32_t s_rspOscShortSamples = 0;
    uint32_t s_rspOscContendedLanes = 0;
    uint32_t s_rspOscContendedSamples = 0;
    uint32_t s_rspOscMultiplicity[5] = {};
    uint32_t s_rspOscBulkRuns = 0;
    uint32_t s_rspOscBulkSamples = 0;
    uint32_t s_rspOscBulkRejected = 0;
    uint32_t s_rspOscFrontFastSamples = 0;
    enum class RspLaneReject : uint8_t {
        Idle,
        Transition,
        Effect,
        Custom,
        Fade,
        Instrument,
        Detune,
        MusicGain,
        MusicBoundary,
        BuzzBoundary,
        StateBoundary,
        Count,
    };
    struct RspLaneRejectProfile {
        uint32_t chunks[(unsigned)RspLaneReject::Count] = {};
        uint32_t samples[(unsigned)RspLaneReject::Count] = {};
    };
    RspLaneRejectProfile s_rspLaneReject;

    inline void rsp_lane_reject(RspLaneReject reason, size_t samples) {
        unsigned const index = (unsigned)reason;
        ++s_rspLaneReject.chunks[index];
        s_rspLaneReject.samples[index] += samples;
    }
#if defined(FAKE08_AUDIO_RSP_BULK_OFF)
    volatile uint8_t g_n64AudioRspBulkAdvance = 2;
#else
    volatile uint8_t g_n64AudioRspBulkAdvance = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_CUSTOM_SPAN_OFF)
    volatile uint8_t g_n64AudioRspCustomSpan = 2;
#else
    volatile uint8_t g_n64AudioRspCustomSpan = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_VARIABLE_OFF)
    volatile uint8_t g_n64AudioRspVariableSpan = 2;
#else
    volatile uint8_t g_n64AudioRspVariableSpan = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_FRONT_OFF)
    volatile uint8_t g_n64AudioRspFrontFast = 2;
#else
    volatile uint8_t g_n64AudioRspFrontFast = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_EFFECT_OFF)
    volatile uint8_t g_n64AudioRspEffectSidecar = 2;
#else
    volatile uint8_t g_n64AudioRspEffectSidecar = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_EARLY_OFF)
    volatile uint8_t g_n64AudioRspEarlyLane = 2;
#else
    volatile uint8_t g_n64AudioRspEarlyLane = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_SQUARE_OFF)
    volatile uint8_t g_n64AudioRspSquare = 2;
#else
    volatile uint8_t g_n64AudioRspSquare = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_TRIANGLE_OFF)
    volatile uint8_t g_n64AudioRspTriangle = 2;
#else
    volatile uint8_t g_n64AudioRspTriangle = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_TILTED_OFF)
    volatile uint8_t g_n64AudioRspTiltedSaw = 2;
#else
    volatile uint8_t g_n64AudioRspTiltedSaw = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_ORGAN_OFF)
    volatile uint8_t g_n64AudioRspOrgan = 2;
#else
    volatile uint8_t g_n64AudioRspOrgan = 1;
#endif
#if defined(FAKE08_AUDIO_RSP_EVENTS)
#if defined(FAKE08_AUDIO_RSP_EVENT_STATE_OFF)
    volatile uint8_t g_n64AudioRspEventState = 2;
#else
    volatile uint8_t g_n64AudioRspEventState = 1;
#endif
#endif

    // Both descriptor planners reject detune before reaching this backend
    // admission test. Keep that proof at the sequencer boundary instead of
    // repeating the packed mod-3 lookup here for every channel/chunk.
    inline bool rsp_osc_kernel_supported_zero_detune(uint8_t instrument,
                                                     uint8_t filters) {
        // SAW's two-cycle buzz state is carried explicitly by the kernel;
        // plain TRIANGLE, SQUARE, and PULSE depend only on fractional phase.
        // The low effect bits other than buzz are consumed by the later fused
        // effect chain, not by the waveform. Only detune requires a second
        // oscillator and therefore remains CPU-owned.
        if (instrument == z8::synth::INST_SAW
            || instrument == z8::synth::INST_PULSE)
            return true;
        if (instrument == z8::synth::INST_TILTED_SAW)
            return g_n64AudioRspTiltedSaw == 1;
        if (instrument == z8::synth::INST_TRIANGLE)
            return (filters & 0x4) == 0
                && g_n64AudioRspTriangle == 1;
        if (instrument == z8::synth::INST_SQUARE)
            return g_n64AudioRspSquare == 1;
        if (instrument == z8::synth::INST_ORGAN)
            return (filters & 0x4) == 0
                && g_n64AudioRspOrgan == 1;
        return false;
    }
}
#endif
// Never samples a memo-off fill. FillAudioBufferFixed alternates g_audioMemo
// per fill to A/B the note memo (see below), and the memo-off arm deliberately
// rebuilds the note cache -- 32-note scan included -- on every channel-sample.
// Averaging the two arms together made st_main read as the mean of the shipping
// path and a path that exists only to be slow, which is not a number about
// anything: it overstated the state machine by ~2x.
#define AUDIO_STAGE_SAMPLE(i) \
    (s_audioStageSampling = g_audioMemo && ((((i) + s_audioStageProfile.calls) & 63) == 0))
// Accumulates everything since the previous mark into `field`. A running
// timestamp rather than a start/stop pair, so consecutive stages cost one
// clock read at each boundary instead of two.
#define AUDIO_STAGE_BEGIN() \
    uint32_t __stage_prev = 0; \
    if (s_audioStageSampling) { s_audioStageProfile.units++; __stage_prev = TICKS_READ(); }
// Same, minus the unit count: the fill runs the front and back halves in two
// passes over each chunk, and a channel-sample is one unit of work however
// many passes it takes. Counting it in both would halve every average.
#define AUDIO_STAGE_RESUME() \
    uint32_t __stage_prev = 0; \
    if (s_audioStageSampling) { __stage_prev = TICKS_READ(); }
#define AUDIO_STAGE_MARK(field) do { \
        if (s_audioStageSampling) { \
            uint32_t __stage_now = TICKS_READ(); \
            s_audioStageProfile.field += __stage_now - __stage_prev; \
            __stage_prev = __stage_now; \
        } \
    } while (0)
#else
#define AUDIO_STAGE_SAMPLE(i) ((void)0)
#define AUDIO_STAGE_BEGIN() ((void)0)
#define AUDIO_STAGE_RESUME() ((void)0)
#define AUDIO_STAGE_MARK(field) ((void)0)
#endif

// Extra marks that exist only to explain the numbers above, not to ship. They
// re-partition the channel loop, so a probe build's stage totals are not
// comparable line-for-line with a normal one's -- read it against itself.
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
#define AUDIO_PROBE_MARK(field) AUDIO_STAGE_MARK(field)
#define AUDIO_MAIN_MARK(active) do { \
        if (s_audioStageSampling) { \
            uint32_t __stage_now = TICKS_READ(); \
            uint32_t const __stage_delta = __stage_now - __stage_prev; \
            s_audioStageProfile.st_main += __stage_delta; \
            if (active) { \
                s_audioStageProfile.mainActive += __stage_delta; \
                s_audioStageProfile.mainActiveCalls++; \
            } \
            __stage_prev = __stage_now; \
        } \
    } while (0)
#else
#define AUDIO_PROBE_MARK(field) ((void)0)
#define AUDIO_MAIN_MARK(active) AUDIO_STAGE_MARK(st_main)
#endif

//playback implementation based on zepto8's
//https://github.com/samhocevar/zepto8/blob/master/src/pico8/sfx.cpp

Audio::Audio(PicoRam* memory){
    _memory = memory;
    _paused = false;
    
    resetAudioState();
}

void Audio::setPaused(bool paused) {
    _paused = paused;
}

void Audio::notifyMemoryWrite(int address, size_t length) {
    constexpr int kSfxStart = 0x3200;
    constexpr int kSfxEnd = 0x4300;
    if (length == 0 || address >= kSfxEnd
        || (int64_t)address + (int64_t)length <= kSfxStart) {
        return;
    }

    int const firstByte = std::max(address, kSfxStart) - kSfxStart;
    int const lastByte = std::min<int64_t>(
        (int64_t)address + (int64_t)length, kSfxEnd) - kSfxStart - 1;
    int const firstSfx = firstByte / (int)sizeof(struct sfx);
    int const lastSfx = lastByte / (int)sizeof(struct sfx);

    for (int chan = 0; chan < 4; ++chan) {
        sfx_note_cache *const caches[] = {
            &_audioStateFixed._sfxChannels[chan].main_sfx.note_cache,
            &_audioStateFixed._sfxChannels[chan].custom_sfx.note_cache,
        };
        for (sfx_note_cache *cache : caches) {
            if (cache->sfx >= firstSfx && cache->sfx <= lastSfx)
                cache->valid = false;
        }
    }
}

void Audio::resetAudioState() {
    _audioState._musicChannel.count = -1;
    _audioState._musicChannel.pattern = -1;
    _audioState._musicChannel.mask = 0;
    _audioState._musicChannel.volume_music = 0.5f;
    _audioState._musicChannel.volume_sfx = 0.5f;
    _audioState._musicChannel.fade_volume = 0.f;
    _audioState._musicChannel.fade_volume_step = 0.f;
    _audioState._musicChannel.offset = -1;
    _audioState._musicChannel.length = 0;

    for(int i = 0; i < 4; i++) {
        _audioState._sfxChannels[i].main_sfx.sfx = -1;
        _audioState._sfxChannels[i].main_sfx.offset = 0;
        _audioState._sfxChannels[i].main_sfx.time = 0;
        _audioState._sfxChannels[i].main_sfx.prev_key = 24;
        _audioState._sfxChannels[i].main_sfx.prev_vol = 0;
        
        _audioState._sfxChannels[i].custom_sfx.sfx = -1;
        _audioState._sfxChannels[i].sfx_music = -1;
        _audioState._sfxChannels[i].length = 0;
        _audioState._sfxChannels[i].can_loop = true;
        _audioState._sfxChannels[i].is_music = false;
        _audioState._sfxChannels[i].fade = 0.0f;
        _audioState._sfxChannels[i].last_main_instrument = 0;
        _audioState._sfxChannels[i].last_main_key = 0;
        _audioState._sfxChannels[i].reverb_index = 0;
        
        // Reset reverb buffers
        std::memset(_audioState._sfxChannels[i].reverb_2, 0, sizeof(_audioState._sfxChannels[i].reverb_2));
        std::memset(_audioState._sfxChannels[i].reverb_4, 0, sizeof(_audioState._sfxChannels[i].reverb_4));
        
        // Reset damp filters
        _audioState._sfxChannels[i].damp1 = z8::filter(z8::filter::type::highshelf, 2400.0f, 1.0f, -6.0f);
        _audioState._sfxChannels[i].damp2 = z8::filter(z8::filter::type::highshelf, 1000.0f, 1.0f, -12.0f);
    }

    _audioStateFixed._musicChannel.count = -1;
    _audioStateFixed._musicChannel.pattern = -1;
    _audioStateFixed._musicChannel.mask = 0;
    _audioStateFixed._musicChannel.volume_music = fixed16_from_float(0.5f);
    _audioStateFixed._musicChannel.volume_sfx = fixed16_from_float(0.5f);
    _audioStateFixed._musicChannel.fade_volume = 0;
    _audioStateFixed._musicChannel.fade_volume_step = 0;
    _audioStateFixed._musicChannel.offset = -FIXED16_ONE;
    _audioStateFixed._musicChannel.length = 0;

    for (int i = 0; i < 4; i++) {
        _audioStateFixed._sfxChannels[i].main_sfx.sfx = -1;
        _audioStateFixed._sfxChannels[i].main_sfx.offset = 0;
        _audioStateFixed._sfxChannels[i].main_sfx.time = 0;
        _audioStateFixed._sfxChannels[i].main_sfx.prev_key = 24;
        _audioStateFixed._sfxChannels[i].main_sfx.prev_vol = 0;
        _audioStateFixed._sfxChannels[i].main_sfx.note_cache.valid = false;

        _audioStateFixed._sfxChannels[i].custom_sfx.sfx = -1;
        _audioStateFixed._sfxChannels[i].custom_sfx.note_cache.valid = false;
        _audioStateFixed._sfxChannels[i].sfx_music = -1;
        _audioStateFixed._sfxChannels[i].length = 0;
        _audioStateFixed._sfxChannels[i].can_loop = true;
        _audioStateFixed._sfxChannels[i].is_music = false;
        _audioStateFixed._sfxChannels[i].fade = 0;
        _audioStateFixed._sfxChannels[i].last_main_instrument = 0;
        _audioStateFixed._sfxChannels[i].last_main_key = 0;
#if !defined(__N64__)
        _audioStateFixed._sfxChannels[i].reverb_index = 0;
        _audioStateFixed._sfxChannels[i].reverb_silence =
            sfxChannel_fixed::kReverbRingSize;

        // Reset reverb buffers
        std::memset(_audioStateFixed._sfxChannels[i].reverb_ring, 0, sizeof(_audioStateFixed._sfxChannels[i].reverb_ring));
#endif

        // damp1/damp2 are shared with _audioState._sfxChannels[i] (see
        // Audio.h) and were already reset above.
    }
#if defined(__N64__)
    // The fused RSP command owns its interleaved reverb ring; the portable
    // per-channel rings above remain the host oracle only.
    n64_audio_rsp_reset();
#endif
}

audioState_t* Audio::getAudioState() {
    return &_audioState;
}

audioState_fixed_t* Audio::getAudioStateFixed() {
    return &_audioStateFixed;
}

int Audio::api_sfx(int sfx, int channel, int offset, int length){
    // SFX index: valid values are 0..63 for actual samples,
    // -1 to stop sound on a channel, -2 to stop looping on a channel
    // Audio channel: valid values are 0..3, -1 (autoselect), or -2 (stop sfx on any channel)

    if (sfx < -2 || sfx > 63 || channel < -2 || channel > 4 || offset > 31)
        return 0;

    // CHANNEL -2: to stop the given sound from playing on any channel
    if (channel == -2) {
        for (int i = 0; i < 4; ++i) {
            if (_audioState._sfxChannels[i].main_sfx.sfx == sfx) {
                _audioState._sfxChannels[i].main_sfx.sfx = -1;
                _audioStateFixed._sfxChannels[i].main_sfx.sfx = -1;
            }
        }
        return 0;
    }

    if (sfx == -1)
    {
        // Stop playing if sfx is a non musical channel
        if (channel != -1)
        {
            if (!_audioState._sfxChannels[channel].is_music) {
                _audioState._sfxChannels[channel].main_sfx.sfx = -1;
                _audioStateFixed._sfxChannels[channel].main_sfx.sfx = -1;
            }
        }
        else
        {
            // stop playing all non musical channels
            for (int i = 0; i < 4; ++i)
            {
                if (!_audioState._sfxChannels[i].is_music) {
                    _audioState._sfxChannels[i].main_sfx.sfx = -1;
                    _audioStateFixed._sfxChannels[i].main_sfx.sfx = -1;
                }
            }
        }
        return 0;
    }

    if (sfx == -2)
    {
        // Stop looping if sfx is a non musical channel
        if (channel != -1)
        {
            if (!_audioState._sfxChannels[channel].is_music) {
                _audioState._sfxChannels[channel].can_loop = false;
                _audioStateFixed._sfxChannels[channel].can_loop = false;
            }
        }
        else
        {
            // stop looping all non musical channels
            for (int i = 0; i < 4; ++i)
            {
                if (!_audioState._sfxChannels[i].is_music) {
                    _audioState._sfxChannels[i].can_loop = false;
                    _audioStateFixed._sfxChannels[i].can_loop = false;
                }
            }
        }
        return 0;
    }

    // Find the first available channel: either a channel that plays
    // nothing, or a channel that is already playing this sample (in
    // this case PICO-8 decides to forcibly reuse that channel, which
    // is reasonable)
    if (channel == -1)
    {
        for (int i = 0; i < 4; ++i)
        {
            if (((1 << i) & _audioState._musicChannel.mask) != 0)
                continue;

            if (_audioState._sfxChannels[i].main_sfx.sfx == -1 ||
                _audioState._sfxChannels[i].main_sfx.sfx == sfx)
            {
                channel = i;
                break;
            }
        }
    }

    // if no free channel is found, stop music's first interruptable channel
    if (channel == -1)
    {
        for (int i = 0; i < 4; ++i)
        {
            if (((1 << i) & _audioState._musicChannel.mask) != 0)
                continue;

            if (_audioState._sfxChannels[i].is_music)
            {
                channel = i;
                break;
            }
        }
    }

    // If still no channel found, the PICO-8 strategy seems to be to
    // stop the channel with fastest speed (if there are several, take the latest one)
    if (channel == -1)
    {
        uint8_t fastest_speed = 255;
        for (int i = 0; i < 4; ++i)
        {
            if (((1 << i) & _audioState._musicChannel.mask) != 0)
                continue;

            int const index = _audioState._sfxChannels[i].main_sfx.sfx;
            if (index < 0 || index >= 64)
                continue;
                
            struct sfx const& sfx_data = _memory->sfx[index];
            if (sfx_data.speed <= fastest_speed)
            {
                channel = i;
                fastest_speed = sfx_data.speed;
            }
        }
    }

    // still no channel found, the sfx is ignored
    if (channel == -1)
        return 0;

    // Stop any channel playing the same sfx
    for (int i = 0; i < 4; ++i)
        if (_audioState._sfxChannels[i].main_sfx.sfx == sfx) {
            _audioState._sfxChannels[i].main_sfx.sfx = -1;
            _audioStateFixed._sfxChannels[i].main_sfx.sfx = -1;
        }

    // if there is already a music playing sfx, store it to be picked back up later before it's replaced
    if (_audioState._sfxChannels[channel].main_sfx.sfx != -1 && _audioState._sfxChannels[channel].is_music)
    {
        _audioState._sfxChannels[channel].sfx_music = _audioState._sfxChannels[channel].main_sfx.sfx;
        _audioStateFixed._sfxChannels[channel].sfx_music = _audioStateFixed._sfxChannels[channel].main_sfx.sfx;
    }

    // Play this sound!
    launch_sfx(sfx, channel, (float)std::max(0, offset), (float)std::max(0, length), false);
    launch_sfx_fixed(sfx, channel, fixed16_from_int(std::max(0, offset)), fixed16_from_int(std::max(0, length)), false);

    return channel;
}

// Sentinel fade_volume_step for an immediate (non-faded) music stop, mirroring
// -FLT_MAX in the float path. Unlike -FLT_MAX, this can't force fade_volume
// negative in a single sample at every rate_denom without overflowing
// fixed16_t (that would need magnitude > 65536*44100), so an immediate stop
// here takes ~1-3 samples (<0.15ms) to reach zero instead of one -- an
// inaudible, oracle-acceptable approximation.
static constexpr fixed16_t FIXED16_HUGE_NEGATIVE = INT32_MIN / 2;

void Audio::api_music(int pattern, int16_t fade_len, int16_t mask){
    // pattern: 0..63, -1 to stop music.
    // fade_len: fade length in milliseconds (default 0)
    // mask: reserved channels

    if (pattern < -1 || pattern > 63)
        return;

    if (pattern == -1)
    {
        // Music will stop when fade out is finished
        _audioState._musicChannel.fade_volume_step = fade_len <= 0 ? -FLT_MAX
                                  : -_audioState._musicChannel.fade_volume * (1000.f / fade_len);
        _audioStateFixed._musicChannel.fade_volume_step = fade_len <= 0 ? FIXED16_HUGE_NEGATIVE
                                  : -fixed16_div_int(fixed16_mul(_audioStateFixed._musicChannel.fade_volume, fixed16_from_int(1000)), fade_len);
        return;
    }

    // Initialise music state for the whole song
    _audioState._musicChannel.count = 0;
    _audioState._musicChannel.mask = mask & 0xf;
    _audioStateFixed._musicChannel.count = 0;
    _audioStateFixed._musicChannel.mask = mask & 0xf;

    _audioState._musicChannel.fade_volume = 1.f;
    _audioState._musicChannel.fade_volume_step = 0.f;
    _audioStateFixed._musicChannel.fade_volume = FIXED16_ONE;
    _audioStateFixed._musicChannel.fade_volume_step = 0;
    if (fade_len > 0)
    {
        _audioState._musicChannel.fade_volume = 0.f;
        _audioState._musicChannel.fade_volume_step = 1000.f / fade_len;
        _audioStateFixed._musicChannel.fade_volume = 0;
        _audioStateFixed._musicChannel.fade_volume_step = fixed16_div_int(fixed16_from_int(1000), fade_len);
    }

    set_music_pattern(pattern);
    set_music_pattern_fixed(pattern);
}

void Audio::set_music_pattern(int pattern) {
    using std::max, std::min;

    // stop all previously playing music sounds
    for (int n = 0; n < 4; ++n)
        if (_audioState._sfxChannels[n].is_music)
        {
            _audioState._sfxChannels[n].main_sfx.sfx = -1;
            _audioState._sfxChannels[n].sfx_music = -1;
        }

    if (pattern < 0 || pattern > 63)
    {
        _audioState._musicChannel.pattern = -1;
        _audioState._musicChannel.count = -1;
        _audioState._musicChannel.offset = -1;
        _audioState._musicChannel.mask = 0;
        _audioState._musicChannel.length = 0.0f;
        return;
    }

    // Get song channels
    uint8_t channels[] = {
        _memory->songs[pattern].getSfx0(),
        _memory->songs[pattern].getSfx1(),
        _memory->songs[pattern].getSfx2(),
        _memory->songs[pattern].getSfx3(),
    };

    // Find music duration
    // if there is at least one non-looping channel:
    // length of the first non-looping channel
    // if not (all channels are looping):
    // length of slowest channel (so it stops when all channels have reached at least 32 steps)

    int16_t duration_looping = -1;
    int16_t duration_no_loop = -1;
    for (int i = 0; i < 4; ++i)
    {
        int n = channels[i];
        if (n & 0x40)
            continue;

        auto &sfx_data = _memory->sfx[n & 0x3f];
        bool has_loop = sfx_data.loopRangeEnd > 0 && sfx_data.loopRangeEnd > sfx_data.loopRangeStart;
        if (has_loop)
        {
            int16_t sfx_duration = 32 * sfx_data.speed;
            duration_looping = max(duration_looping, sfx_duration);
        }
        else
        {
            // take duration of first non_looping channel
            int16_t end_time = 32;
            if (sfx_data.loopRangeEnd == 0 && sfx_data.loopRangeStart > 0)
            {
                end_time = min<int16_t>(end_time, sfx_data.loopRangeStart);
            }
            duration_no_loop = end_time * sfx_data.speed;
            break;
        }
    }

    int16_t duration = duration_no_loop > 0 ? duration_no_loop : duration_looping;
    if (duration <= 0)
    {
        // Default duration if no valid sfx found
        duration = 32;
    }

    // Initialise music state for the current pattern
    _audioState._musicChannel.pattern = pattern;
    _audioState._musicChannel.offset = 0;
    _audioState._musicChannel.length = (float)duration;

    // Play music sfx on active channels
    for (int i = 0; i < 4; ++i)
    {
        int n = channels[i];
        if (n & 0x40)
            continue;

        if (_audioState._sfxChannels[i].main_sfx.sfx == -1)
        {
            launch_sfx(n, i, 0, 0, true);
        }
        else
        {
            // if there is already a sfx playing, we store the music one to be played later, when the current sfx stop
            _audioState._sfxChannels[i].sfx_music = n;
        }
    }
}

// Fixed-point mirror of set_music_pattern. The duration/channel computation
// below reads only cart data (_memory), never _audioState, so it's safe to
// recompute independently rather than share -- it's deterministic and will
// always agree with the float path's computation.
void Audio::set_music_pattern_fixed(int pattern) {
    using std::max, std::min;

    // stop all previously playing music sounds
    for (int n = 0; n < 4; ++n)
        if (_audioStateFixed._sfxChannels[n].is_music)
        {
            _audioStateFixed._sfxChannels[n].main_sfx.sfx = -1;
            _audioStateFixed._sfxChannels[n].sfx_music = -1;
        }

    if (pattern < 0 || pattern > 63)
    {
        _audioStateFixed._musicChannel.pattern = -1;
        _audioStateFixed._musicChannel.count = -1;
        _audioStateFixed._musicChannel.offset = -FIXED16_ONE;
        _audioStateFixed._musicChannel.mask = 0;
        _audioStateFixed._musicChannel.length = 0;
        return;
    }

    // Get song channels
    uint8_t channels[] = {
        _memory->songs[pattern].getSfx0(),
        _memory->songs[pattern].getSfx1(),
        _memory->songs[pattern].getSfx2(),
        _memory->songs[pattern].getSfx3(),
    };

    int16_t duration_looping = -1;
    int16_t duration_no_loop = -1;
    for (int i = 0; i < 4; ++i)
    {
        int n = channels[i];
        if (n & 0x40)
            continue;

        auto &sfx_data = _memory->sfx[n & 0x3f];
        bool has_loop = sfx_data.loopRangeEnd > 0 && sfx_data.loopRangeEnd > sfx_data.loopRangeStart;
        if (has_loop)
        {
            int16_t sfx_duration = 32 * sfx_data.speed;
            duration_looping = max(duration_looping, sfx_duration);
        }
        else
        {
            int16_t end_time = 32;
            if (sfx_data.loopRangeEnd == 0 && sfx_data.loopRangeStart > 0)
            {
                end_time = min<int16_t>(end_time, sfx_data.loopRangeStart);
            }
            duration_no_loop = end_time * sfx_data.speed;
            break;
        }
    }

    int16_t duration = duration_no_loop > 0 ? duration_no_loop : duration_looping;
    if (duration <= 0)
    {
        duration = 32;
    }

    // Initialise music state for the current pattern
    _audioStateFixed._musicChannel.pattern = pattern;
    _audioStateFixed._musicChannel.offset = 0;
    _audioStateFixed._musicChannel.length = fixed16_from_int(duration);

    // Play music sfx on active channels
    for (int i = 0; i < 4; ++i)
    {
        int n = channels[i];
        if (n & 0x40)
            continue;

        if (_audioStateFixed._sfxChannels[i].main_sfx.sfx == -1)
        {
            launch_sfx_fixed(n, i, 0, 0, true);
        }
        else
        {
            _audioStateFixed._sfxChannels[i].sfx_music = n;
        }
    }
}

void Audio::launch_sfx(int16_t sfx, int16_t chan, float offset, float length, bool is_music)
{
    _audioState._sfxChannels[chan].main_sfx.sfx = sfx;
    _audioState._sfxChannels[chan].main_sfx.offset = std::max(0.f, offset);
    _audioState._sfxChannels[chan].main_sfx.time = 0.f;
    _audioState._sfxChannels[chan].length = std::max(0.f, length);
    _audioState._sfxChannels[chan].can_loop = true;
    _audioState._sfxChannels[chan].is_music = is_music;
    _audioState._sfxChannels[chan].last_main_instrument = 0xff;
    _audioState._sfxChannels[chan].last_main_key = 0xff;
    // Playing an instrument starting with the note C-2 and the
    // slide effect causes no noticeable pitch variation in PICO-8,
    // so I assume this is the default value for "previous key".
    _audioState._sfxChannels[chan].main_sfx.prev_key = 24;
    // There is no default value for "previous volume".
    _audioState._sfxChannels[chan].main_sfx.prev_vol = 0.f;
}

void Audio::launch_sfx_fixed(int16_t sfx, int16_t chan, fixed16_t offset, fixed16_t length, bool is_music)
{
    _audioStateFixed._sfxChannels[chan].main_sfx.sfx = sfx;
    _audioStateFixed._sfxChannels[chan].main_sfx.offset = std::max<fixed16_t>(0, offset);
    _audioStateFixed._sfxChannels[chan].main_sfx.time = 0;
    _audioStateFixed._sfxChannels[chan].main_sfx.note_cache.valid = false;
    _audioStateFixed._sfxChannels[chan].length = std::max<fixed16_t>(0, length);
    _audioStateFixed._sfxChannels[chan].can_loop = true;
    _audioStateFixed._sfxChannels[chan].is_music = is_music;
    _audioStateFixed._sfxChannels[chan].last_main_instrument = 0xff;
    _audioStateFixed._sfxChannels[chan].last_main_key = 0xff;
    _audioStateFixed._sfxChannels[chan].main_sfx.prev_key = 24;
    _audioStateFixed._sfxChannels[chan].main_sfx.prev_vol = 0;
}

static float key_to_freq(float key)
{
    using std::exp2;
    return 440.f * exp2((key - 33.f) / 12.f);
}

// Every call site passes an integer key in 0..63 (PICO-8's chromatic note
// range), so this is fully precomputable rather than just fixed-pointable --
// a 64-entry LUT built once from the existing float formula (to avoid
// hand-transcribing 64 constants) replaces the exp2() call entirely.
static fixed16_t key_to_freq_fixed(int key)
{
    static fixed16_t lut[64];
    static bool initialized = false;
    if (!initialized)
    {
        for (int k = 0; k < 64; ++k)
            lut[k] = fixed16_from_float(key_to_freq((float)k));
        initialized = true;
    }
    return lut[key];
}

#if defined(__N64__)
// Give the cold synth-side arpeggio initializer a zero-byte alias for the
// existing private lookup. Keeping the implementation private preserves the
// compiler's established hot Audio.o code generation and cache colors.
__asm__(".global n64_audio_key_to_freq_fixed\n"
        "n64_audio_key_to_freq_fixed = _ZL17key_to_freq_fixedi\n");
#endif

int16_t Audio::getCurrentSfxId(int channel){
    return _audioState._sfxChannels[channel].main_sfx.sfx;
}

int Audio::getCurrentNoteNumber(int channel){
    return _audioState._sfxChannels[channel].main_sfx.sfx < 0 
        ? -1
        : (int)_audioState._sfxChannels[channel].main_sfx.offset;
}

int16_t Audio::getCurrentMusic(){
    return _audioState._musicChannel.pattern;
}

int16_t Audio::getMusicPatternCount(){
    return _audioState._musicChannel.count;
}

int16_t Audio::getMusicTickCount(){
    return (int16_t)_audioState._musicChannel.offset;
}

// SFX playback-rate constants, memoized. offset_per_second and
// offset_per_frame depend only on the SFX's speed byte and the channel's
// sample rate, neither of which can change during a buffer fill -- but
// update_sfx_state_fixed was recomputing both with a 64-bit integer divide
// per channel per sample.
//
// That is not a micro-optimization here. On the N64 the audio fill is ~65% of
// a whole frame, and profiling the fixed path (see FillAudioBufferFixed's
// AUDIO_STAGE_MARK instrumentation) put roughly half of *that* in the state
// machine rather than in the oscillator or the filters. A VR4300 ddiv is ~69
// cycles and these run up to four times per channel-sample (the main SFX's
// plus a custom instrument's). Measured by the paired A/B in
// FillAudioBufferFixed: 5.5% off the whole fill, for bit-identical output.
//
// The whole domain is small enough to table exhaustively: speed is a uint8
// clamped to 1..255 and rate_denom is one of exactly two values. Values are
// computed with the same fixed16_div_int calls they replace, so this is
// bit-identical to the code it stands in for -- deliberately, so the existing
// fixed-vs-float diff test (test/audiotests.cpp) stays a valid check on it.
namespace {
    struct sfx_rate {
        fixed16_t per_second;
        fixed16_t per_frame;
    };

    // The A/B that proved this memo is behind AUDIO_MEMO_PROBE now, not on by
    // default. It used to toggle on every N64 build, which meant every shipped
    // ROM spent half its fills rebuilding the note cache on every
    // channel-sample on purpose -- 32-note scan and all. Per 448-frame fill,
    // measured in one binary: 23281us memo-on against 33812us memo-off on the
    // plain audio bench, 42722us against 67883us on lemmings. What shipped was
    // the mean of the two, so the harness was costing 18% of the audio fill on
    // the bench and 23% on lemmings. It also poisoned every stage number the
    // profiler above ever printed, since half the samples came from the slow
    // arm. Constant here so the off arms below fold away entirely rather than
    // sit in the loop's instruction footprint.
#if defined(FAKE08_AUDIO_MEMOPROBE)
    bool g_audioMemo = true;
#else
    constexpr bool g_audioMemo = true;
#endif

#if defined(FAKE08_AUDIO_STEADY_PROBE)
    bool g_audioSteady = false;
#else
    constexpr bool g_audioSteady = true;
#endif

#if defined(FAKE08_AUDIO_FASTDIV_PROBE)
    bool g_audioFastDiv = false;
#endif

#if defined(FAKE08_AUDIO_STATEFAST_PROBE)
    bool g_audioStateFast = false;
#else
    constexpr bool g_audioStateFast = true;
#endif

    inline fixed16_t audio_div_positive(fixed16_t value, uint32_t denom)
    {
#if defined(FAKE08_AUDIO_FASTDIV_PROBE)
        if (!g_audioFastDiv)
            return fixed16_div_int(value, (int32_t)denom);
#endif
        return fixed16_div_int_positive(value, denom);
    }

    sfx_rate sfx_rate_for(int speed, int32_t rate_denom)
    {
        if (!g_audioMemo)
        {
            fixed16_t const per_second = fixed16_div_int(fixed16_from_int(22050), 183 * speed);
            return { per_second, fixed16_div_int(per_second, rate_denom) };
        }

        static sfx_rate table[2][256];
        static bool initialized = false;
        if (!initialized)
        {
            for (int half = 0; half < 2; ++half)
            {
                int32_t const denom = half ? 44100 : 22050;
                for (int s = 1; s < 256; ++s)
                {
                    // PICO-8 exports instruments as 22050 Hz WAV files with 183
                    // samples per speed unit per note, so this is how much we
                    // should advance.
                    fixed16_t const per_second = fixed16_div_int(fixed16_from_int(22050), 183 * s);
                    table[half][s].per_second = per_second;
                    table[half][s].per_frame = fixed16_div_int(per_second, denom);
                }
            }
            initialized = true;
        }
        return table[rate_denom == 44100 ? 1 : 0][speed];
    }

    // Note volumes are a 3-bit field, so the divide-by-7 that normalizes them
    // has only eight possible answers. Same motivation as sfx_rate_for above,
    // and likewise computed with the call it replaces so the result is
    // bit-identical.
    fixed16_t note_volume_fixed(int raw_volume)
    {
        if (!g_audioMemo)
            return fixed16_div_int(fixed16_from_int(raw_volume & 7), 7);

        static fixed16_t table[8];
        static bool initialized = false;
        if (!initialized)
        {
            for (int v = 0; v < 8; ++v)
                table[v] = fixed16_div_int(fixed16_from_int(v), 7);
            initialized = true;
        }
        return table[raw_volume & 7];
    }

    // The note memo's identity is wider than its note index because custom
    // instruments can change their frequency factor every sample and the
    // hardware half-rate bits can change between fills. Keep that validation
    // explicit, but let callers place it at the rate those inputs can change:
    // once per fill for main SFX, once per sample for a custom instrument.
    inline void validate_note_cache_identity(
        sfx_state_fixed &sfx, fixed16_t freq_factor, fixed16_t length,
        bool is_music, bool half_rate, int32_t rate_denom)
    {
        sfx_note_cache &memo = sfx.note_cache;
        if (memo.valid
            && (memo.sfx != sfx.sfx
                || memo.freq_factor != freq_factor
                || memo.length != length
                || memo.rate_denom != rate_denom
                || memo.half_rate != half_rate
                || memo.is_music != is_music)) {
            memo.valid = false;
        }
    }
}

void Audio::update_sfx_state(sfx_state& cur_sfx, z8::synth_param& new_synth, 
                              float freq_factor, float length, bool is_music, 
                              bool can_loop, bool half_rate, double inv_frames_per_second)
{
    using std::fabs, std::fmod, std::floor, std::max;

    if (cur_sfx.sfx == -1) return;

    int const index = cur_sfx.sfx;
    assert(index >= 0 && index < 64);
    struct sfx const& sfx_data = _memory->sfx[index];

    // Speed must be 1—255 otherwise the SFX is invalid
    int const speed = max(1, (int)sfx_data.speed);

    double const offset = cur_sfx.offset;
    double const time = cur_sfx.time;

    // PICO-8 exports instruments as 22050 Hz WAV files with 183 samples
    // per speed unit per note, so this is how much we should advance
    double const offset_per_second = 22050.0 / (183.0 * speed);
    double const offset_per_frame = offset_per_second * inv_frames_per_second;
    double next_offset = offset + offset_per_frame;
    double next_time = time + offset_per_frame;

    // Handle SFX loops. From the documentation: "Looping is turned
    // off when the start index >= end index".
    float const loop_range = float(sfx_data.loopRangeEnd - sfx_data.loopRangeStart);
    if (loop_range > 0.f && next_offset >= sfx_data.loopRangeEnd && can_loop)
    {
        next_offset = fmod(next_offset - sfx_data.loopRangeStart, loop_range)
            + sfx_data.loopRangeStart;
    }

    bool has_end = false;
    float end_time = 32.f;
    if (length > 0.0f)
    {
        has_end = true;
        end_time = length;
    }
    // in pico 8, strangely, len is not applied to musical sfx except for pattern len calculation
    // it's probably a bug
    if (!is_music && sfx_data.loopRangeEnd == 0 && sfx_data.loopRangeStart > 0)
    {
        has_end = true;
        end_time = std::min<float>(end_time, sfx_data.loopRangeStart);
    }
    // if there is no loop, we end after the length
    if (loop_range <= 0.f)
    {
        has_end = true;
        // if not a music sfx, check where is the last note to early stop
        if (!is_music)
        {
            int last_note = 0;
            for (int n = 0; n < 32; ++n)
            {
                if (sfx_data.notes[n].getVolume() > 0)
                {
                    last_note = std::min(32, n + 1);
                }
            }
            end_time = std::min(end_time, float(last_note));
        }
    }

    if (offset < 32)
    {
        int const note_id = (int)floor(offset);
        int const next_note_id = (int)floor(next_offset);

        uint8_t key = sfx_data.notes[note_id].getKey();
        float volume = sfx_data.notes[note_id].getVolume() / 7.f;
        float freq = key_to_freq(key) * freq_factor;

        if (volume > 0.f)
        {
            int const fx = sfx_data.notes[note_id].getEffect();

            // Apply effect, if any
            switch (fx)
            {
            case FX_NO_EFFECT:
                break;
            case FX_SLIDE:
            {
                float t = (float)fmod(offset, 1.0);
                // From the documentation: "Slide to the next note and volume",
                // but it's actually _from_ the _prev_ note and volume.
                freq = lerp(key_to_freq((float)cur_sfx.prev_key), freq, t);
                if (cur_sfx.prev_vol > 0.f)
                    volume = lerp(cur_sfx.prev_vol, volume, t);
                break;
            }
            case FX_VIBRATO:
            {
                // Triangle wave modulation at 7.5 Hz, depth = half a semitone.
                // The original code had fabs() wrapping only fmod(), producing
                // a sawtooth modulation. Correct form: fabs(fmod(...) - 0.5).
                float t = (float)(fabs(fmod(7.5 * offset / offset_per_second, 1.0) - 0.5) - 0.25);
                freq = lerp(freq, freq * 1.059463094359f, t);
                break;
            }
            case FX_DROP:
                freq *= 1.f - (float)fmod(offset, 1.0);
                break;
            case FX_FADE_IN:
                volume *= (float)fmod(offset, 1.0);
                break;
            case FX_FADE_OUT:
                volume *= 1.f - (float)fmod(offset, 1.0);
                break;
            case FX_ARP_FAST:
            case FX_ARP_SLOW:
            {
                // From the documentation:
                // "6 arpeggio fast  //  Iterate over groups of 4 notes at speed of 4
                //  7 arpeggio slow  //  Iterate over groups of 4 notes at speed of 8"
                // "If the SFX speed is <= 8, arpeggio speeds are halved to 2, 4"
                int const m = (speed <= 8 ? 32 : 16) / (fx == FX_ARP_FAST ? 4 : 8);
                int const n = (int)(m * 7.5 * offset / offset_per_second);
                int const arp_note = (note_id & ~3) | (n & 3);
                freq = key_to_freq(sfx_data.notes[arp_note].getKey());
                break;
            }
            }

            if (half_rate) freq *= 0.5f;

            new_synth.key = key;
            new_synth.freq = freq;
            new_synth.instrument = sfx_data.notes[note_id].getWaveform();
            new_synth.custom = sfx_data.notes[note_id].getCustom();
            new_synth.filters = sfx_data.filters;
            new_synth.volume = volume;
            new_synth.is_music = is_music;

            new_synth.phi = new_synth.phi + (float)(freq * inv_frames_per_second);
        }

        if (next_note_id != note_id)
        {
            cur_sfx.prev_key = sfx_data.notes[note_id].getKey();
            cur_sfx.prev_vol = sfx_data.notes[note_id].getVolume() / 7.f;
        }
    }

    cur_sfx.offset = next_offset;
    cur_sfx.time = next_time;

    if (has_end && next_time >= end_time)
    {
        cur_sfx.sfx = -1;
    }
}

// Fixed-point mirror of update_sfx_state. rate_denom is the plain-integer
// sample rate divisor (22050, or 44100 under half_rate) -- see the note on
// fixed16_div_int in fixedpoint.h for why this isn't a precomputed Q16.16
// reciprocal like the float path's inv_frames_per_second.
// Rebuilds the note memo (see sfx_note_cache in Audio.h). Everything here was
// previously redone for every channel of every sample; it only actually
// changes when the note index does.
//
// The arpeggio cache's phase-transition work lives beside the cold waveform
// code in synth.cpp. On N64 the helper consumes part of the existing I-cache
// tail reservation, keeping every subsequent code/data address fixed.
extern "C" void init_arp_cache(const struct sfx& sfx_data,
                               sfx_note_cache& memo,
                               int note_id, fixed16_t offset);

void Audio::rebuild_note_cache(sfx_state_fixed& cur_sfx, int note_id, bool note_in_range,
                               fixed16_t freq_factor, fixed16_t length, bool is_music,
                               bool half_rate, int32_t rate_denom)
{
    struct sfx const& sfx_data = _memory->sfx[cur_sfx.sfx];
    sfx_note_cache &memo = cur_sfx.note_cache;

    memo.valid = true;
    memo.sfx = cur_sfx.sfx;
    memo.note_id = note_id;
    memo.freq_factor = freq_factor;
    memo.length = length;
    memo.rate_denom = rate_denom;
    memo.half_rate = half_rate;
    memo.is_music = is_music;

    // Speed must be 1—255 otherwise the SFX is invalid
    memo.speed = std::max(1, (int)sfx_data.speed);

    // See sfx_rate_for: the per-speed/per-rate advance constants.
    sfx_rate const rate = sfx_rate_for(memo.speed, rate_denom);
    memo.offset_per_second = rate.per_second;
    memo.offset_per_frame = rate.per_frame;

    // From the documentation: "Looping is turned off when the start index >=
    // end index".
    memo.loop_start = fixed16_from_int(sfx_data.loopRangeStart);
    memo.loop_end = fixed16_from_int(sfx_data.loopRangeEnd);
    memo.loop_range = fixed16_from_int(sfx_data.loopRangeEnd - sfx_data.loopRangeStart);

    memo.has_end = false;
    memo.end_time = fixed16_from_int(32);
    if (length > 0)
    {
        memo.has_end = true;
        memo.end_time = length;
    }
    // in pico 8, strangely, len is not applied to musical sfx except for pattern len calculation
    // it's probably a bug
    if (!is_music && sfx_data.loopRangeEnd == 0 && sfx_data.loopRangeStart > 0)
    {
        memo.has_end = true;
        memo.end_time = std::min(memo.end_time, memo.loop_start);
    }
    // if there is no loop, we end after the length
    if (memo.loop_range <= 0)
    {
        memo.has_end = true;
        // if not a music sfx, check where is the last note to early stop.
        // This 32-note scan is the single most expensive thing in here, and it
        // used to run once per channel per sample.
        if (!is_music)
        {
            int last_note = 0;
            for (int n = 0; n < 32; ++n)
            {
                if (sfx_data.notes[n].getVolume() > 0)
                {
                    last_note = std::min(32, n + 1);
                }
            }
            memo.end_time = std::min(memo.end_time, fixed16_from_int(last_note));
        }
    }

    if (!note_in_range)
    {
        // Past the end of the note array; the caller never reads the note
        // fields in this case, but leave them inert rather than indexing
        // notes[note_id] out of bounds to fill them.
        memo.fx = FX_NO_EFFECT;
        memo.base_volume = 0;
        return;
    }

    memo.fx = sfx_data.notes[note_id].getEffect();
    memo.key = sfx_data.notes[note_id].getKey();
    memo.instrument = sfx_data.notes[note_id].getWaveform();
    memo.custom = sfx_data.notes[note_id].getCustom();
    memo.filters = sfx_data.filters;
    memo.base_volume = note_volume_fixed(sfx_data.notes[note_id].getVolume());
    memo.base_freq = fixed16_mul(key_to_freq_fixed(memo.key), freq_factor);

    // Only meaningful without an effect -- every other effect recomputes freq
    // from the offset's fractional part on each sample.
    memo.freq = half_rate ? fixed16_mul(memo.base_freq, fixed16_from_float(0.5f)) : memo.base_freq;
    memo.phi_step = fixed16_div_int(memo.freq, rate_denom);

    if (memo.fx == FX_ARP_FAST || memo.fx == FX_ARP_SLOW)
        // Arpeggios select a new note only a few dozen times per second, but
        // the old effect path selected the rate, multiplied, divided, and
        // looked that note up at 22,050 Hz.
        // Effect notes do not use base_freq/freq/phi_step after rebuild, so
        // reuse those fields for rate multiplier/current frequency/next
        // offset threshold without growing the 8 KiB-contended channel state.
        init_arp_cache(sfx_data, memo, note_id, cur_sfx.offset);
}

// Keep the effect machinery out of update_sfx_state_fixed's common path.
// More than half of ld45's audible notes have no effect, yet this switch made
// the active-note updater 1.5KB and put it in direct-mapped I-cache conflict
// with the 2KB oscillator. The no-effect path needs only memoized copies and
// one phase add; effect notes pay this call without bloating that hot body.
static __attribute__((noinline))
void apply_sfx_effect_fixed(const struct sfx& sfx_data,
                            sfx_state_fixed& cur_sfx,
                            sfx_note_cache& memo,
                            int note_id, fixed16_t offset,
                            bool half_rate, int32_t rate_denom,
                            z8::fixed_synth_param& new_synth)
{
    uint8_t const key = memo.key;
    fixed16_t volume = memo.base_volume;
    fixed16_t freq = memo.base_freq;
    int const fx = memo.fx;

    switch (fx)
    {
    case FX_NO_EFFECT:
        break;
    case FX_SLIDE:
    {
        fixed16_t t = fixed16_frac(offset);
        // From the documentation: "Slide to the next note and volume",
        // but it's actually _from_ the _prev_ note and volume.
        freq = fixed16_lerp(key_to_freq_fixed(cur_sfx.prev_key), freq, t);
        if (cur_sfx.prev_vol > 0)
            volume = fixed16_lerp(cur_sfx.prev_vol, volume, t);
        break;
    }
    case FX_VIBRATO:
    {
        // Triangle wave modulation at 7.5 Hz, depth = half a semitone.
        fixed16_t inner = fixed16_div(
            fixed16_mul(fixed16_from_float(7.5f), offset),
            memo.offset_per_second);
        fixed16_t t = fixed16_abs(
            fixed16_frac(inner) - fixed16_from_float(0.5f))
            - fixed16_from_float(0.25f);
        freq = fixed16_lerp(
            freq, fixed16_mul(freq, fixed16_from_float(1.059463094359f)), t);
        break;
    }
    case FX_DROP:
        freq = fixed16_mul(freq, FIXED16_ONE - fixed16_frac(offset));
        break;
    case FX_FADE_IN:
        volume = fixed16_mul(volume, fixed16_frac(offset));
        break;
    case FX_FADE_OUT:
        volume = fixed16_mul(volume, FIXED16_ONE - fixed16_frac(offset));
        break;
    case FX_ARP_FAST:
    case FX_ARP_SLOW:
    {
        // The cold helper caches the first offset at which the selected arp
        // phase changes. Ordinary samples now need only this compare; rate
        // selection, multiply, divide, and note lookup run at <= 60 Hz.
        if (offset >= memo.phi_step)
            init_arp_cache(sfx_data, memo, note_id, offset);
        freq = memo.freq;
        break;
    }
    }

    if (half_rate)
        freq = fixed16_mul(freq, fixed16_from_float(0.5f));

    new_synth.key = key;
    new_synth.freq = freq;
    new_synth.instrument = memo.instrument;
    new_synth.custom = memo.custom;
    new_synth.filters = memo.filters;
    new_synth.volume = volume;
    new_synth.is_music = memo.is_music;
    // Frequencies are strictly non-negative and fit in int32 throughout the
    // PICO-8 note/detune domain, so avoid a 64-bit VR4300 ddiv here. Effect
    // notes take this path every sample; normal notes use memo.phi_step.
    new_synth.phi += audio_div_positive(freq, (uint32_t)rate_denom);
}

#if defined(__N64__) && !defined(FAKE08_AUDIO_FASTDIV_PROBE)
// The offset-threshold arpeggio path shrinks the effect helper by 0xa0 bytes.
// Keep that win without recoloring the following hot updater/fill cluster;
// this dead reservation occupies the retired instructions instead.
extern "C" __attribute__((used, noinline, aligned(1)))
void n64_audio_arp_layout_pad()
{
    __asm__ volatile(".space 0x98\n");
}
#endif

bool Audio::update_sfx_state_fixed(sfx_state_fixed& cur_sfx, z8::fixed_synth_param& new_synth,
                                    fixed16_t freq_factor, fixed16_t length, bool is_music,
                                    bool can_loop, bool half_rate, int32_t rate_denom)
{
    if (cur_sfx.sfx == -1) return false;

    assert(cur_sfx.sfx >= 0 && cur_sfx.sfx < 64);
    struct sfx const& sfx_data = _memory->sfx[cur_sfx.sfx];

    fixed16_t const offset = cur_sfx.offset;
    fixed16_t const time = cur_sfx.time;
    int const note_id = fixed16_to_int(offset);
    bool const note_in_range = offset < fixed16_from_int(32);

    sfx_note_cache &memo = cur_sfx.note_cache;
    // Callers validate the fill- or sample-rate identity fields before entry.
    // The note index is the only remaining key that changes in every normal
    // active stream, so this hot function only checks that one. !g_audioMemo
    // remains the paired A/B arm that deliberately rebuilds every sample.
    bool const memo_hit =
        g_audioMemo && memo.valid && memo.note_id == note_id;
    if (!memo_hit)
    {
        rebuild_note_cache(cur_sfx, note_id, note_in_range, freq_factor, length,
                           is_music, half_rate, rate_denom);
    }

    fixed16_t next_offset = offset + memo.offset_per_frame;
    fixed16_t next_time = time + memo.offset_per_frame;

    if (memo.loop_range > 0 && next_offset >= memo.loop_end && can_loop)
    {
        fixed16_t rel = next_offset - memo.loop_start;
        next_offset = fixed16_fmod(rel, memo.loop_range) + memo.loop_start;
    }

    if (note_in_range)
    {
        int const next_note_id = fixed16_to_int(next_offset);
        uint8_t key = memo.key;
        fixed16_t volume = memo.base_volume;

        if (volume > 0 && memo.fx == FX_NO_EFFECT)
        {
            // The whole point of the memo: no note lookup, no key_to_freq, no
            // half-rate multiply and no divide for the phase step.
            new_synth.key = key;
            new_synth.freq = memo.freq;
            new_synth.instrument = memo.instrument;
            new_synth.custom = memo.custom;
            new_synth.filters = memo.filters;
            new_synth.volume = volume;
            new_synth.is_music = is_music;

            new_synth.phi = new_synth.phi + memo.phi_step;
        }
        else if (volume > 0)
            apply_sfx_effect_fixed(
                sfx_data, cur_sfx, memo, note_id, offset,
                half_rate, rate_denom, new_synth);

        if (next_note_id != note_id)
        {
            cur_sfx.prev_key = memo.key;
            cur_sfx.prev_vol = memo.base_volume;
        }
    }

    cur_sfx.offset = next_offset;
    cur_sfx.time = next_time;

    if (memo.has_end && next_time >= memo.end_time)
    {
        cur_sfx.sfx = -1;
    }

    // A cache hit on a normal, audible note proves that the parameters used
    // by harsh-change detection are identical to the previous sample. The
    // note-transition sample misses the memo (the cached note_id is still the
    // old one), as do poked SFX data and fill-identity changes. Effects and
    // custom instruments deliberately stay on the conservative path because
    // their frequency/volume can evolve within a note.
    return g_audioSteady && memo_hit
        && memo.fx == FX_NO_EFFECT && !memo.custom
        && memo.base_volume > 0;
}

// filters/8 is only five bits. Pack its repeating mod-3 detune result into
// two bits per value so the per-sample path is a variable shift and mask,
// not GCC's long multiply/shift sequence for `(filters / 8) % 3`.
static inline uint8_t filter_detune(uint8_t filters)
{
    constexpr uint64_t packed = UINT64_C(0x4924924924924924);
    return (uint8_t)((packed >> ((filters >> 3) * 2)) & 3u);
}

float Audio::get_synth_sample(z8::synth_param& params)
{
    // Play note
    float waveform = z8::synth::waveform(params);

    uint8_t detune = filter_detune(params.filters);
    if (detune != 0 && params.instrument != z8::synth::INST_NOISE)
    {
        // detune is a second wave slightly offset
        float factor = 1.0f;
        if (params.instrument == z8::synth::INST_TRIANGLE) 
            factor = (detune == 1) ? 3.0f / 4.0f : 3.0f / 2.0f; // triangle detune adds a fourth or a fifth
        else if (params.instrument == z8::synth::INST_ORGAN) 
            factor = (detune == 1) ? 200.0f / 199.0f : 800.0f / 199.0f; // slight offset, detune 2 at 2 octave above
        else if (params.instrument == z8::synth::INST_PHASER) 
            factor = (detune == 1) ? 49.0f / 50.0f : 400.0f / 199.0f;
        else 
            factor = (detune == 1) ? 200.0f / 199.0f : 400.0f / 199.0f; // others are slight offset, detune 2 at 1 octave above

        z8::synth_param second_wave = params;
        second_wave.phi *= factor;
        if (detune == 2 && params.instrument == z8::synth::INST_ORGAN) 
            second_wave.instrument = z8::synth::INST_TRIANGLE; // organ second wave seems to be simpler
        waveform += z8::synth::waveform(second_wave) * 0.5f;
    }

    float volume = params.volume;

    // Apply master music volume from fade in/out
    if (params.is_music)
    {
        volume *= _audioState._musicChannel.fade_volume * _audioState._musicChannel.volume_music;
    }
    else
    {
        volume *= _audioState._musicChannel.volume_sfx;
    }

    return std::clamp(waveform * volume, -1.0f, 1.0f);
}

fixed16_t Audio::get_synth_sample_fixed(z8::fixed_synth_param& params,
                                        fixed16_t master_gain)
{
#if defined(__N64__) && !defined(FAKE08_AUDIO_DETAIL_PROBE)
    // Split the 0x40-byte detune saving around this body. This branch shifts
    // the wrapper's working set by one I$ line while the unreachable tail pad
    // below keeps every following function at its established address.
    __asm__ volatile(
        "b 1f\n"
        "nop\n"
        ".space 0x18\n"
        "1:\n");
#endif
#if defined(__N64__) && defined(FAKE08_AUDIO_DETAIL_PROBE)
    if (s_audioStageSampling && params.instrument < 8)
        s_audioStageProfile.synthInstrument[params.instrument]++;
#endif
    // Play note
    fixed16_t waveform = z8::synth::waveform_fixed(params);

    uint8_t detune = filter_detune(params.filters);
    if (detune != 0 && params.instrument != z8::synth::INST_NOISE)
    {
        // detune is a second wave slightly offset
        fixed16_t factor = FIXED16_ONE;
        if (params.instrument == z8::synth::INST_TRIANGLE)
            factor = (detune == 1) ? fixed16_div_int(fixed16_from_int(3), 4) : fixed16_div_int(fixed16_from_int(3), 2);
        else if (params.instrument == z8::synth::INST_ORGAN)
            factor = (detune == 1) ? fixed16_div_int(fixed16_from_int(200), 199) : fixed16_div_int(fixed16_from_int(800), 199);
        else if (params.instrument == z8::synth::INST_PHASER)
            factor = (detune == 1) ? fixed16_div_int(fixed16_from_int(49), 50) : fixed16_div_int(fixed16_from_int(400), 199);
        else
            factor = (detune == 1) ? fixed16_div_int(fixed16_from_int(200), 199) : fixed16_div_int(fixed16_from_int(400), 199);

        z8::fixed_synth_param second_wave = params;
        second_wave.phi = fixed16_mul(second_wave.phi, factor);
        if (detune == 2 && params.instrument == z8::synth::INST_ORGAN)
            second_wave.instrument = z8::synth::INST_TRIANGLE; // organ second wave seems to be simpler
#if defined(__N64__) && defined(FAKE08_AUDIO_DETAIL_PROBE)
        if (s_audioStageSampling && second_wave.instrument < 8)
            s_audioStageProfile.synthDetune[second_wave.instrument]++;
#endif
        waveform += fixed16_mul(z8::synth::waveform_fixed(second_wave), fixed16_from_float(0.5f));
    }

    // The caller shares this gain across every music channel in the sample.
    // Only channel 0 can advance the music fade, and it does so before any
    // oscillator runs, so computing it there removes a multiply and several
    // Audio-object loads from each music-channel sample without changing the
    // fixed-point operation order.
    fixed16_t const volume = fixed16_mul(params.volume, master_gain);

    return fixed16_clamp(fixed16_mul(waveform, volume), -FIXED16_ONE, FIXED16_ONE);
}

#if defined(__N64__) && !defined(FAKE08_AUDIO_DETAIL_PROBE)
// filter_detune recovers 0x40 bytes from the fixed synth wrapper. Keep that
// space as unreachable text so the steady helper, fill loop, oscillator, and
// every downstream section retain their replay-swept cache colors.
extern "C" __attribute__((used, noinline, aligned(1)))
void n64_audio_detune_layout_pad()
{
    __asm__ volatile(".space 0x18\n");
}
#endif

void Audio::FillAudioBuffer(void *audioBuffer, size_t offset, size_t size){
    if (audioBuffer == nullptr) {
        return;
    }

    uint32_t *buffer = (uint32_t *)audioBuffer;

    // Output silence when paused
    if (_paused) {
        for (size_t i = 0; i < size; ++i){
            buffer[i] = 0;
        }
        return;
    }

    for (size_t i = 0; i < size; ++i){
        int32_t sample = 0;
        float channel_mix = 0.0f;

        bool is_pause = _memory->drawState.soundPauseState == 1;

        for (int chan = 0; chan < 4; ++chan) {
            double inv_frames_per_second = ((_memory->hwState.half_rate & (1 << chan)) ? 0.5 : 1.0) / 22050.0;

            sfxChannel& channel_state = _audioState._sfxChannels[chan];

            // Advance music using the first channel
            if (chan == 0 && _audioState._musicChannel.pattern != -1 && !is_pause)
            {
                double const offset_per_second = 22050.0 / 183.0;
                double const offset_per_frame = offset_per_second * inv_frames_per_second;
                _audioState._musicChannel.offset += offset_per_frame;
                _audioState._musicChannel.fade_volume += (float)(_audioState._musicChannel.fade_volume_step * inv_frames_per_second);
                _audioState._musicChannel.fade_volume = clamp(_audioState._musicChannel.fade_volume, 0.f, 1.f);

                if (_audioState._musicChannel.fade_volume_step < 0 && _audioState._musicChannel.fade_volume <= 0)
                {
                    set_music_pattern(-1);
                }
                else if (_audioState._musicChannel.offset >= _audioState._musicChannel.length)
                {
                    int16_t next_pattern = _audioState._musicChannel.pattern + 1;
                    int16_t next_count = _audioState._musicChannel.count + 1;
                    if (_memory->songs[_audioState._musicChannel.pattern].getStop())
                    {
                        next_pattern = -1;
                        next_count = -1;
                    }
                    else if (_memory->songs[_audioState._musicChannel.pattern].getLoop())
                        while (--next_pattern > 0 && !_memory->songs[next_pattern].getStart())
                            ;

                    _audioState._musicChannel.count = next_count;
                    set_music_pattern(next_pattern);
                }
            }

            // if no sfx is playing and there is a music sfx stored
            if (channel_state.main_sfx.sfx == -1 && channel_state.sfx_music != -1 && !is_pause)
            {
                int const index = channel_state.sfx_music;
                assert(index >= 0 && index < 64);
                struct sfx const& sfx_data = _memory->sfx[index];

                // compute offset to start the sfx to
                bool want_play = true;
                int const speed = std::max(1, (int)sfx_data.speed);
                double new_offset = _audioState._musicChannel.offset / speed;

                float const loop_range = (float)(sfx_data.loopRangeEnd - sfx_data.loopRangeStart);
                if (loop_range > 0.f && channel_state.can_loop)
                {
                    if (new_offset > sfx_data.loopRangeStart)
                        new_offset = std::fmod(new_offset - sfx_data.loopRangeStart, loop_range) + sfx_data.loopRangeStart;
                }
                else
                {
                    if (new_offset > 32.0)
                        want_play = false;
                }

                if (want_play)
                {
                    launch_sfx(index, chan, (float)new_offset, 0, true);
                }
                channel_state.sfx_music = -1;
            }

            z8::synth_param& last_synth = channel_state.last_synth;
            z8::synth_param new_synth;
            new_synth.phi = last_synth.phi;
            new_synth.last_advance = last_synth.last_advance;
            new_synth.last_sample = last_synth.last_sample;
            float value = 0.0f;

            if (!is_pause)
            {
                double main_sfx_base_offset = channel_state.main_sfx.offset;
                bool half_rate = _memory->hwState.half_rate & (1 << (chan + 4));
                // update main sfx
                update_sfx_state(channel_state.main_sfx, new_synth, 1.0f, channel_state.length, 
                                channel_state.is_music, channel_state.can_loop, half_rate, inv_frames_per_second);

                bool restart_custom = new_synth.instrument != channel_state.last_main_instrument || 
                                      new_synth.key != channel_state.last_main_key;
                channel_state.last_main_instrument = new_synth.instrument;
                channel_state.last_main_key = new_synth.key;

                if (new_synth.volume > 0.0f)
                {
                    if (new_synth.custom)
                    {
                        // also need to restart if main_sfx loops (new offset is before base offset)
                        if (channel_state.main_sfx.offset < main_sfx_base_offset) restart_custom = true;
                        // also need to restart if custom_sfx.sfx == -1 (it has ended) and main_sfx.offset is changing integer
                        if (channel_state.custom_sfx.sfx == -1 && 
                            std::floor(main_sfx_base_offset) != std::floor(channel_state.main_sfx.offset)) 
                            restart_custom = true;

                        if (restart_custom)
                        {
                            channel_state.custom_sfx.sfx = new_synth.instrument;
                            channel_state.custom_sfx.offset = 0.0;
                            channel_state.custom_sfx.time = 0.0;
                        }
                        new_synth.phi = last_synth.phi;
                        float const freq_base = key_to_freq(24); // C2
                        float freq_factor = new_synth.freq / freq_base;
                        float main_sfx_volume = new_synth.volume;
                        update_sfx_state(channel_state.custom_sfx, new_synth, freq_factor, 0.0f, false, true, half_rate, inv_frames_per_second);
                        new_synth.volume *= main_sfx_volume;
                    }
                    value = get_synth_sample(new_synth);
                }
            }

            // detect harsh changes of states, and do a small fade
            float freq_threshold = std::min(new_synth.freq, last_synth.freq) * 0.01f;
            if (std::abs(new_synth.volume - last_synth.volume) > 0.1f
                || std::abs(new_synth.freq - last_synth.freq) > freq_threshold
                || new_synth.instrument != last_synth.instrument)
            {
                if (channel_state.fade <= 0.0f) // avoid continuous fades, it messes with noise algo
                {
                    channel_state.fade_synth = last_synth;
                }
                channel_state.fade = 1.0f;
                // reset phi between notes so we don't get very big values that would lose precision
                new_synth.phi = std::fmod(new_synth.phi, 1.0f);
            }
            last_synth = new_synth;

            uint8_t reverb = (last_synth.filters / 24) % 3;
            uint8_t dampen = (last_synth.filters / 72) % 3;
            float chan_reverb1_value = reverb == 1 ? 1.0f : 0.0f;
            float chan_reverb2_value = reverb == 2 ? 1.0f : 0.0f;
            float chan_damp1_value = dampen == 1 ? 1.0f : 0.0f;
            float chan_damp2_value = dampen == 2 ? 1.0f : 0.0f;

            if (channel_state.fade > 0.0f)
            {
                channel_state.fade_synth.phi = channel_state.fade_synth.phi + 
                    (float)(channel_state.fade_synth.freq * inv_frames_per_second);
                float value_fade = get_synth_sample(channel_state.fade_synth);
                
                value = lerp(value, value_fade, channel_state.fade);

                // Also mix fade filter values
                uint8_t fade_reverb = (channel_state.fade_synth.filters / 24) % 3;
                uint8_t fade_dampen = (channel_state.fade_synth.filters / 72) % 3;
                chan_reverb1_value = lerp(chan_reverb1_value, fade_reverb == 1 ? 1.0f : 0.0f, channel_state.fade);
                chan_reverb2_value = lerp(chan_reverb2_value, fade_reverb == 2 ? 1.0f : 0.0f, channel_state.fade);
                chan_damp1_value = lerp(chan_damp1_value, fade_dampen == 1 ? 1.0f : 0.0f, channel_state.fade);
                chan_damp2_value = lerp(chan_damp2_value, fade_dampen == 2 ? 1.0f : 0.0f, channel_state.fade);

                channel_state.fade -= (float)(130.0 * inv_frames_per_second);
            }

            // hw can force fx passes
            if (_memory->hwState.reverb & (1 << (chan + 4))) chan_reverb1_value = 1.0f;
            if (_memory->hwState.reverb & (1 << chan)) chan_reverb2_value = 1.0f;
            if (_memory->hwState.lowpass & (1 << (chan + 4))) chan_damp1_value = 1.0f;
            if (_memory->hwState.lowpass & (1 << chan)) chan_damp2_value = 1.0f;
            
            if (chan_reverb1_value > 0.0f) 
                value += chan_reverb1_value * channel_state.reverb_2[channel_state.reverb_index % 366] * 0.5f;
            if (chan_reverb2_value > 0.0f) 
                value += chan_reverb2_value * channel_state.reverb_4[channel_state.reverb_index % 732] * 0.5f;

            channel_state.reverb_2[channel_state.reverb_index % 366] = value;
            channel_state.reverb_4[channel_state.reverb_index % 732] = value;
            ++channel_state.reverb_index;

            float value_damp1 = channel_state.damp1.run(value);
            if (chan_damp1_value > 0.0f) value = lerp(value, value_damp1, chan_damp1_value);

            float value_damp2 = channel_state.damp2.run(value);
            if (chan_damp2_value > 0.0f) value = lerp(value, value_damp2, chan_damp2_value);

            int16_t chan_sample = (int16_t)(32767.99f * std::clamp(value, -0.99f, 0.99f));

            // Apply hardware distort
            // Both variants are pure bitmasks in real PICO-8 -- they clear
            // low precision bits and leave the sample where it is. They do NOT
            // rescale the quantized value back toward full scale, which is
            // what this code used to do (/0x1000 * 0x1249); that made the
            // effect louder as well as crunchier, and in the second variant it
            // overflowed int16 and flipped sign on loud bass.
            //
            // Verified against PICO-8 0.2.7 by recording its own audio output
            // (extcmd("audio_rec")) from a full-volume sawtooth and reading the
            // sample values back: variant A produced exactly {0, +-4096, +-8192}
            // and variant B produced values of the form (top nibble | 0..7).
            // The old formula would have produced multiples of 4681, which
            // appear nowhere in the recordings -- nor does the constant 0x1249
            // appear anywhere in the PICO-8 binary.
            if (_memory->hwState.distort & (1 << chan))
            {
                // Sign-magnitude: masks the magnitude, so the result can never
                // grow. A plain AND would round away from zero for negatives
                // and can *increase* magnitude -- the recording rules that out,
                // since this variant never reached the -12288 that the plain-AND
                // variant below does on the same input.
                int32_t mag = chan_sample < 0 ? -(int32_t)chan_sample : (int32_t)chan_sample;
                mag &= 0xf000;
                chan_sample = (int16_t)(chan_sample < 0 ? -mag : mag);
            }
            else if (_memory->hwState.distort & (1 << (chan + 4)))
            {
                // Plain AND, deliberately not sign-aware -- that asymmetry is
                // the difference between the two variants.
                chan_sample = (int16_t)(chan_sample & 0xf007);
            }
            channel_mix += chan_sample;
        }

        sample = (int32_t)std::clamp(channel_mix, -32767.9f, 32767.9f);

        //buffer is stereo, so just send the mono sample to both channels
        buffer[i] = ((uint32_t)(uint16_t)sample << 16) | ((uint16_t)sample);
    }
}

#if defined(__N64__)
// Keep diagnostics out of the sample producer's I-cache footprint. None of
// this participates in audio semantics; it runs once per fill and prints only
// after a much longer accumulation window.
static __attribute__((noinline))
void n64_audio_fill_profile_end(uint32_t fillStart, size_t frames)
{
    {
        static uint32_t fillTicks = 0, fillCount = 0;
        fillTicks += TICKS_SINCE(fillStart);
        if (++fillCount >= 256) {
            debugf("audio fill: %dus per fill (%lu frames each)\n",
                TIMER_MICROS(fillTicks / fillCount), (unsigned long)frames);
            fillTicks = fillCount = 0;
        }
    }

#if defined(FAKE08_AUDIO_MEMOPROBE)
    {
        static uint32_t memoOn = 0, memoOff = 0, pairs = 0;
        uint32_t const elapsed = TICKS_SINCE(fillStart);
        if (g_audioMemo) memoOn += elapsed; else memoOff += elapsed;
        if (++pairs >= 256) {
            debugf("audio memo A/B: on=%dus off=%dus per fill (%lu fills each)\n",
                TIMER_MICROS(memoOn / (pairs / 2)),
                TIMER_MICROS(memoOff / (pairs / 2)), pairs / 2);
            memoOn = memoOff = pairs = 0;
        }
        g_audioMemo = true;
    }
#endif

#if defined(FAKE08_AUDIO_STEADY_PROBE)
    {
        static uint32_t steadyOn = 0, steadyOff = 0, pairs = 0;
        uint32_t const elapsed = TICKS_SINCE(fillStart);
        if (g_audioSteady) steadyOn += elapsed; else steadyOff += elapsed;
        if (++pairs >= 256) {
            debugf("audio steady A/B: on=%dus off=%dus per fill (%lu fills each)\n",
                TIMER_MICROS(steadyOn / (pairs / 2)),
                TIMER_MICROS(steadyOff / (pairs / 2)), pairs / 2);
            steadyOn = steadyOff = pairs = 0;
        }
    }
#endif

#if defined(FAKE08_AUDIO_FASTDIV_PROBE)
    {
        static uint32_t fastOn = 0, fastOff = 0, pairs = 0;
        uint32_t const elapsed = TICKS_SINCE(fillStart);
        if (g_audioFastDiv) fastOn += elapsed; else fastOff += elapsed;
        if (++pairs >= 256) {
            debugf("audio fastdiv A/B: on=%dus off=%dus per fill (%lu fills each)\n",
                TIMER_MICROS(fastOn / (pairs / 2)),
                TIMER_MICROS(fastOff / (pairs / 2)), pairs / 2);
            fastOn = fastOff = pairs = 0;
        }
    }
#endif

#if defined(FAKE08_AUDIO_STATEFAST_PROBE)
    {
        static uint32_t fastOn = 0, fastOff = 0, pairs = 0;
        uint32_t const elapsed = TICKS_SINCE(fillStart);
        if (g_audioStateFast) fastOn += elapsed; else fastOff += elapsed;
        if (++pairs >= 256) {
            debugf("audio statefast A/B: on=%dus off=%dus per fill (%lu fills each)\n",
                TIMER_MICROS(fastOn / (pairs / 2)),
                TIMER_MICROS(fastOff / (pairs / 2)), pairs / 2);
            fastOn = fastOff = pairs = 0;
        }
    }
#endif

    if (++s_audioStageProfile.calls < 128)
        return;

    AudioStageProfile const &p = s_audioStageProfile;
    uint32_t const units = p.units ? p.units : 1;
    uint32_t const state = p.state + p.st_music + p.st_pre + p.st_main
        + p.st_custom + p.st_fade + p.st_fx
        + p.px_harsh + p.px_decode + p.px_hwfx;
    uint32_t const total = state + p.synth + p.reverb + p.filter + p.stage;
    auto const cycles_per = [units](uint32_t ticks) {
        return (uint32_t)((uint64_t)ticks * 2u / units);
    };
    debugf("audio stages (cycles/chan-sample): state=%lu synth=%lu reverb=%lu filter=%lu total=%lu\n",
        cycles_per(state), cycles_per(p.synth), cycles_per(p.reverb),
        cycles_per(p.filter), cycles_per(total));
    debugf("audio handoff/occupancy: stage=%lu cycles/chan-sample reverb=%lu%% damp=%lu%% fade=%lu%%\n",
        cycles_per(p.stage),
        (unsigned long)((uint64_t)p.reverbOn * 100u / units),
        (unsigned long)((uint64_t)p.dampOn * 100u / units),
        (unsigned long)((uint64_t)p.fadeOn * 100u / units));
    debugf("audio state split (cycles/chan-sample): music=%lu main=%lu custom=%lu fade=%lu fx=%lu mix=%lu\n",
        cycles_per(p.st_music), cycles_per(p.st_main),
        cycles_per(p.st_custom), cycles_per(p.st_fade),
        cycles_per(p.st_fx), cycles_per(p.state));
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    debugf("audio probe (cpu cycles): pre=%lu main_insitu=%lu main_warm=%lu (%lu calls)\n",
        cycles_per(p.st_pre),
        p.mainActiveCalls
            ? (uint32_t)((uint64_t)p.mainActive * 2u / p.mainActiveCalls) : 0,
        p.warmCalls ? (uint32_t)((uint64_t)p.warm * 2u / p.warmCalls) : 0,
        (unsigned long)p.warmCalls);
    debugf("audio fx split (cycles/chan-sample): harsh=%lu decode=%lu hwfx=%lu rest=%lu\n",
        cycles_per(p.px_harsh), cycles_per(p.px_decode),
        cycles_per(p.px_hwfx), cycles_per(p.st_fx));
    debugf("audio synth census (primary tri/tilt/saw/square/pulse/organ/noise/phaser): %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)p.synthInstrument[0],
        (unsigned long)p.synthInstrument[1],
        (unsigned long)p.synthInstrument[2],
        (unsigned long)p.synthInstrument[3],
        (unsigned long)p.synthInstrument[4],
        (unsigned long)p.synthInstrument[5],
        (unsigned long)p.synthInstrument[6],
        (unsigned long)p.synthInstrument[7]);
    debugf("audio synth census (detune tri/tilt/saw/square/pulse/organ/noise/phaser): %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)p.synthDetune[0],
        (unsigned long)p.synthDetune[1],
        (unsigned long)p.synthDetune[2],
        (unsigned long)p.synthDetune[3],
        (unsigned long)p.synthDetune[4],
        (unsigned long)p.synthDetune[5],
        (unsigned long)p.synthDetune[6],
        (unsigned long)p.synthDetune[7]);
    debugf("audio RSP oscillator census (tri/tilt/saw/square/pulse/organ): %lu/%lu/%lu/%lu/%lu/%lu; segments=%lu\n",
        (unsigned long)p.rspEligible[0],
        (unsigned long)p.rspEligible[1],
        (unsigned long)p.rspEligible[2],
        (unsigned long)p.rspEligible[3],
        (unsigned long)p.rspEligible[4],
        (unsigned long)p.rspEligible[5],
        (unsigned long)p.rspEligibleSegments);
    debugf("audio RSP organ census (plain/buzz): %lu/%lu\n",
        (unsigned long)p.rspOrganPlain,
        (unsigned long)p.rspOrganBuzz);
#endif
    uint32_t const denom = total ? total : 1;
    debugf("audio stages (%% of measured): state=%lu%% synth=%lu%% reverb=%lu%% filter=%lu%% stage=%lu%%\n",
        (unsigned long)((uint64_t)state * 100u / denom),
        (unsigned long)((uint64_t)p.synth * 100u / denom),
        (unsigned long)((uint64_t)p.reverb * 100u / denom),
        (unsigned long)((uint64_t)p.filter * 100u / denom),
        (unsigned long)((uint64_t)p.stage * 100u / denom));
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    debugf("audio RSP oscillator kernel: chunks=%lu lanes=%lu samples=%lu\n",
        (unsigned long)s_rspOscKernelChunks,
        (unsigned long)s_rspOscKernelLanes,
        (unsigned long)s_rspOscKernelSamples);
    debugf("audio RSP oscillator coverage: candidates=%lu/%lu short=%lu/%lu contended=%lu/%lu multiplicity=%lu,%lu,%lu,%lu,%lu\n",
        (unsigned long)s_rspOscCandidateLanes,
        (unsigned long)s_rspOscCandidateSamples,
        (unsigned long)s_rspOscShortLanes,
        (unsigned long)s_rspOscShortSamples,
        (unsigned long)s_rspOscContendedLanes,
        (unsigned long)s_rspOscContendedSamples,
        (unsigned long)s_rspOscMultiplicity[0],
        (unsigned long)s_rspOscMultiplicity[1],
        (unsigned long)s_rspOscMultiplicity[2],
        (unsigned long)s_rspOscMultiplicity[3],
        (unsigned long)s_rspOscMultiplicity[4]);
    debugf("audio CPU steady spans: lanes=%lu samples=%lu\n",
        (unsigned long)s_cpuSteadyLanes,
        (unsigned long)s_cpuSteadySamples);
    debugf("audio custom steady spans: lanes=%lu samples=%lu\n",
        (unsigned long)s_customSteadyLanes,
        (unsigned long)s_customSteadySamples);
    debugf("audio custom variable spans: lanes=%lu samples=%lu enabled=%u\n",
        (unsigned long)s_customVariableLanes,
        (unsigned long)s_customVariableSamples,
        (unsigned)(g_n64AudioRspVariableSpan == 1));
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    debugf("audio custom span instruments tri/tilt/saw/square/pulse/organ/noise/phaser: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customSteadyInstrument[0],
        (unsigned long)s_customSteadyInstrument[1],
        (unsigned long)s_customSteadyInstrument[2],
        (unsigned long)s_customSteadyInstrument[3],
        (unsigned long)s_customSteadyInstrument[4],
        (unsigned long)s_customSteadyInstrument[5],
        (unsigned long)s_customSteadyInstrument[6],
        (unsigned long)s_customSteadyInstrument[7]);
    debugf("audio custom span rejects state/memo/fx/shape/music/boundary: %lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customSpanReject[0],
        (unsigned long)s_customSpanReject[1],
        (unsigned long)s_customSpanReject[2],
        (unsigned long)s_customSpanReject[3],
        (unsigned long)s_customSpanReject[4],
        (unsigned long)s_customSpanReject[5]);
    debugf("audio custom rejected fx outer none/slide/vib/drop/fadein/fadeout/arpfast/arpslow: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customOuterFx[0],
        (unsigned long)s_customOuterFx[1],
        (unsigned long)s_customOuterFx[2],
        (unsigned long)s_customOuterFx[3],
        (unsigned long)s_customOuterFx[4],
        (unsigned long)s_customOuterFx[5],
        (unsigned long)s_customOuterFx[6],
        (unsigned long)s_customOuterFx[7]);
    debugf("audio custom rejected fx nested none/slide/vib/drop/fadein/fadeout/arpfast/arpslow: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customNestedFx[0],
        (unsigned long)s_customNestedFx[1],
        (unsigned long)s_customNestedFx[2],
        (unsigned long)s_customNestedFx[3],
        (unsigned long)s_customNestedFx[4],
        (unsigned long)s_customNestedFx[5],
        (unsigned long)s_customNestedFx[6],
        (unsigned long)s_customNestedFx[7]);
    debugf("audio custom rejected fx instruments tri/tilt/saw/square/pulse/organ/noise/phaser: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customFxInstrument[0],
        (unsigned long)s_customFxInstrument[1],
        (unsigned long)s_customFxInstrument[2],
        (unsigned long)s_customFxInstrument[3],
        (unsigned long)s_customFxInstrument[4],
        (unsigned long)s_customFxInstrument[5],
        (unsigned long)s_customFxInstrument[6],
        (unsigned long)s_customFxInstrument[7]);
    debugf("audio custom shape reject reasons outer/nested/outer-silent/nested-silent/detune/stateful: %lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customShapeReject[0],
        (unsigned long)s_customShapeReject[1],
        (unsigned long)s_customShapeReject[2],
        (unsigned long)s_customShapeReject[3],
        (unsigned long)s_customShapeReject[4],
        (unsigned long)s_customShapeReject[5]);
    debugf("audio custom shape reject instruments tri/tilt/saw/square/pulse/organ/noise/phaser: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_customShapeInstrument[0],
        (unsigned long)s_customShapeInstrument[1],
        (unsigned long)s_customShapeInstrument[2],
        (unsigned long)s_customShapeInstrument[3],
        (unsigned long)s_customShapeInstrument[4],
        (unsigned long)s_customShapeInstrument[5],
        (unsigned long)s_customShapeInstrument[6],
        (unsigned long)s_customShapeInstrument[7]);
#endif
    debugf("audio steady bulk advance: runs=%lu samples=%lu rejected=%lu enabled=%u\n",
        (unsigned long)s_rspOscBulkRuns,
        (unsigned long)s_rspOscBulkSamples,
        (unsigned long)s_rspOscBulkRejected,
        (unsigned)(g_n64AudioRspBulkAdvance == 1));
    debugf("audio RSP lane rejects chunks idle/trans/fx/custom/fade/inst/detune/gain/music/buzz/state: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_rspLaneReject.chunks[0],
        (unsigned long)s_rspLaneReject.chunks[1],
        (unsigned long)s_rspLaneReject.chunks[2],
        (unsigned long)s_rspLaneReject.chunks[3],
        (unsigned long)s_rspLaneReject.chunks[4],
        (unsigned long)s_rspLaneReject.chunks[5],
        (unsigned long)s_rspLaneReject.chunks[6],
        (unsigned long)s_rspLaneReject.chunks[7],
        (unsigned long)s_rspLaneReject.chunks[8],
        (unsigned long)s_rspLaneReject.chunks[9],
        (unsigned long)s_rspLaneReject.chunks[10]);
    debugf("audio RSP lane rejects samples idle/trans/fx/custom/fade/inst/detune/gain/music/buzz/state: %lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu/%lu\n",
        (unsigned long)s_rspLaneReject.samples[0],
        (unsigned long)s_rspLaneReject.samples[1],
        (unsigned long)s_rspLaneReject.samples[2],
        (unsigned long)s_rspLaneReject.samples[3],
        (unsigned long)s_rspLaneReject.samples[4],
        (unsigned long)s_rspLaneReject.samples[5],
        (unsigned long)s_rspLaneReject.samples[6],
        (unsigned long)s_rspLaneReject.samples[7],
        (unsigned long)s_rspLaneReject.samples[8],
        (unsigned long)s_rspLaneReject.samples[9],
        (unsigned long)s_rspLaneReject.samples[10]);
    debugf("audio steady bulk front: samples=%lu enabled=%u\n",
        (unsigned long)s_rspOscFrontFastSamples,
        (unsigned)(g_n64AudioRspFrontFast == 1));
    s_rspOscKernelChunks = s_rspOscKernelLanes = s_rspOscKernelSamples = 0;
    s_cpuSteadyLanes = s_cpuSteadySamples = 0;
    s_customSteadyLanes = s_customSteadySamples = 0;
    s_customVariableLanes = s_customVariableSamples = 0;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    for (uint32_t &count : s_customSteadyInstrument) count = 0;
    for (uint32_t &count : s_customSpanReject) count = 0;
    for (uint32_t &count : s_customOuterFx) count = 0;
    for (uint32_t &count : s_customNestedFx) count = 0;
    for (uint32_t &count : s_customFxInstrument) count = 0;
    for (uint32_t &count : s_customShapeReject) count = 0;
    for (uint32_t &count : s_customShapeInstrument) count = 0;
#endif
    s_rspOscCandidateLanes = s_rspOscCandidateSamples = 0;
    s_rspOscShortLanes = s_rspOscShortSamples = 0;
    s_rspOscContendedLanes = s_rspOscContendedSamples = 0;
    for (uint32_t &count : s_rspOscMultiplicity) count = 0;
    s_rspOscBulkRuns = s_rspOscBulkSamples = s_rspOscBulkRejected = 0;
    s_rspOscFrontFastSamples = 0;
    s_rspLaneReject = RspLaneRejectProfile{};
#endif
    s_audioStageProfile = AudioStageProfile{};
}
#endif

// Fixed-point mirror of FillAudioBuffer (the RSP-oracle path -- see
// fixedpoint.h). Driven by _audioStateFixed, which api_sfx/api_music keep in
// lockstep with _audioState. test/audiotests.cpp diffs its output against
// FillAudioBuffer's; on N64 it is also the live playback path, called from
// n64_audio_rsp_fill_buffer.
void Audio::FillAudioBufferFixed(void *audioBuffer, size_t offset, size_t size){
    if (audioBuffer == nullptr) {
        return;
    }

    uint32_t *buffer = (uint32_t *)audioBuffer;

    // Output silence when paused
    if (_paused) {
        for (size_t i = 0; i < size; ++i){
            buffer[i] = 0;
        }
        return;
    }

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS)
    // Begin only after the two legitimate early exits above. The event path
    // is closed by n64_audio_rsp_fill_end below; arming it in the wrapper left
    // a paused/silent fill looking like a nested live job on the next poll.
    n64_audio_rsp_event_fill_begin(size);
#endif

#if defined(FAKE08_AUDIO_MEMOPROBE)
    // Paired A/B of the rate memo: flip it on and off on alternate fills and
    // time both halves in the same binary. Comparing two separately-compiled
    // builds turned out to be worthless here -- an *untouched* float engine
    // moved 13% between two of them, because adding any code shifts function
    // addresses and this loop is very sensitive to the VR4300's 16K
    // direct-mapped I-cache. Alternating within one binary holds the layout
    // fixed and interleaves the two variants over the same material, so the
    // difference that survives is the memo's and nothing else. The memo is
    // bit-exact either way (see sfx_rate_for), so this changes timing only,
    // never output.
    g_audioMemo = (s_audioStageProfile.calls & 1) == 0;
#endif
#if defined(FAKE08_AUDIO_STEADY_PROBE)
    // Alternate fills in one binary. The audio result is identical, so each
    // arm sees the same deterministic replay without perturbing guest state.
    g_audioSteady = !g_audioSteady;
#endif
#if defined(FAKE08_AUDIO_FASTDIV_PROBE)
    // Paired fills share guest state, code placement, and replay material.
    g_audioFastDiv = !g_audioFastDiv;
#endif
#if defined(FAKE08_AUDIO_STATEFAST_PROBE)
    // The fast and fallback arms are sample-identical, so alternate them in
    // one ROM to hold code placement and replay material constant.
    g_audioStateFast = !g_audioStateFast;
#endif
#if defined(__N64__)
    uint32_t const fillStart = TICKS_READ();
#if defined(FAKE08_AUDIO_ARESPROF)
    // Ares-only hardware-model counters. Aggregate enough fills to amortize
    // ISViewer output. Together with the existing wall clock this
    // distinguishes less retired work from a lucky I$/D$ phase -- the
    // distinction that made WonderSwan's layout sweeps actionable instead of
    // a linker lottery. Compare observer builds only against observer builds.
    uint64_t const aresCyclesStart =
        emux_prof_read(-1, EMUX_PROF_CYCLES);
    uint64_t const aresInsnsStart =
        emux_prof_read(-1, EMUX_PROF_INSNS);
    uint64_t const aresIHitsStart =
        emux_prof_read(-1, EMUX_PROF_ICACHE_HITS);
    uint64_t const aresIMissStart =
        emux_prof_read(-1, EMUX_PROF_ICACHE_MISSES);
    uint64_t const aresDMissStart =
        emux_prof_read(-1, EMUX_PROF_DCACHE_MISSES);
#endif
#endif

    // The fill runs in chunks: the CPU produces oscillator samples and five
    // compact planes, then one RSP command runs reverb -> damp1 -> damp2 ->
    // clamp/scale/distort -> mix. The split is exact: nothing in that effect
    // tail feeds back into the state machine or oscillator.
    //
    // The point of the split is that the back half is now a self-contained
    // block of work with no CPU-side dependencies, which is what lets the N64
    // hand it to the RSP and run ahead on the next chunk's front half while
    // the RSP works. kAudioChunk is 32 because
    // that is the RSP kernel's block size -- SYNTH_MIX_SAMPLES in rsp_synth.S,
    // one DMEM buffer's worth of 8-lane hi/lo pairs.
    constexpr size_t kAudioChunk = 32;
#if !defined(__N64__)
    fixed16_t stage_value[kAudioChunk][4];
    fixed16_t stage_damp1[kAudioChunk][4];
    fixed16_t stage_damp2[kAudioChunk][4];
#endif

    // Hoisted out of the sample loop: Lua cannot run during a fill, so nothing
    // can poke the hardware distort register while one is in progress.
    uint8_t const distort_a = (uint8_t)(_memory->hwState.distort & 0xF);
    uint8_t const distort_b = (uint8_t)((_memory->hwState.distort >> 4) & 0xF);

#if defined(__N64__)
    // The dampen pair lives on the float engine's channel objects, which carry
    // separate float and fixed state (see Audio.h); the RSP path reads and
    // writes only the fixed half.
    z8::filter *damp_f1[4], *damp_f2[4];
    for (int chan = 0; chan < 4; ++chan) {
        damp_f1[chan] = &_audioState._sfxChannels[chan].damp1;
        damp_f2[chan] = &_audioState._sfxChannels[chan].damp2;
    }
#endif

    // Everything here is read out of hwState and is constant for the whole
    // buffer, so it moves out of the per-sample loop. Read per channel-sample it
    // was four loads, four shifts and four tests for the fx forcing plus two
    // more for the rate; read once per fill it is free. That block measured 33
    // of every channel-sample's cycles on lootslime and 40 on ld45
    // (`make AUDIO_PROBE=1`, the "audio fx split" line).
    //
    // WHY IT IS CONSTANT, precisely, because the hoist is only as good as this:
    // the sole writers of these registers are cart Lua (poke, and the PicoRam
    // union aliases 0x5f40..0x5f43 onto them) and host input polling, and this
    // function's only callers are the N64 main loop -- vm.cpp calls it straight
    // after Step() on the same stack -- and the tests. The N64 registers no
    // libdragon audio callback, and nothing here runs on another thread, so no
    // writer can interleave with a fill. The pre-existing distort hoist above
    // already depends on the same thing.
    //
    // This does NOT generalise to the float engine: SDL-family hosts fill that
    // one from an audio callback thread while Lua runs. Wiring this engine into
    // a callback host would invalidate every hoist below.
    struct ChannelFillConst {
        int32_t rate_denom;
        fixed16_t fade_decay;
        bool half_rate;
        bool force_reverb1, force_reverb2, force_damp1, force_damp2;
    };
    ChannelFillConst chanConst[4];
    for (int chan = 0; chan < 4; ++chan) {
        ChannelFillConst &cc = chanConst[chan];
        cc.rate_denom     = (_memory->hwState.half_rate & (1 << chan)) ? 44100 : 22050;
        cc.fade_decay     = fixed16_div_int_positive(
            fixed16_from_int(130), (uint32_t)cc.rate_denom);
        cc.half_rate      = (_memory->hwState.half_rate & (1 << (chan + 4))) != 0;
        cc.force_reverb1  = (_memory->hwState.reverb    & (1 << (chan + 4))) != 0;
        cc.force_reverb2  = (_memory->hwState.reverb    & (1 << chan)) != 0;
        cc.force_damp1    = (_memory->hwState.lowpass   & (1 << (chan + 4))) != 0;
        cc.force_damp2    = (_memory->hwState.lowpass   & (1 << chan)) != 0;

        // Main-SFX identity cannot change during this synchronous fill except
        // through launch_sfx_fixed, which invalidates explicitly. Pay these
        // six comparisons four times per fill rather than once per active
        // channel-sample.
        sfxChannel_fixed &channel = _audioStateFixed._sfxChannels[chan];
        validate_note_cache_identity(
            channel.main_sfx, FIXED16_ONE, channel.length,
            channel.is_music, cc.half_rate, cc.rate_denom);
    }

    // The music clock belongs to channel 0, and neither its sample rate nor
    // fade rate can change while this synchronous fill runs. Compute both
    // increments once instead of looking up the former and dividing for the
    // latter on every output sample. This also makes an active master fade
    // cheap; its per-sample sequence remains exactly the same.
    fixed16_t const music_offset_step =
        sfx_rate_for(1, chanConst[0].rate_denom).per_frame;
    fixed16_t const music_fade_step =
        _audioStateFixed._musicChannel.fade_volume_step == 0
            ? 0
            : fixed16_div_int(
                _audioStateFixed._musicChannel.fade_volume_step,
                chanConst[0].rate_denom);
    fixed16_t const sfx_master_gain =
        _audioStateFixed._musicChannel.volume_sfx;
    fixed16_t const static_music_master_gain = fixed16_mul(
        _audioStateFixed._musicChannel.fade_volume,
        _audioStateFixed._musicChannel.volume_music);
    bool const music_gain_changes =
        _audioStateFixed._musicChannel.fade_volume_step != 0;

    // The four filter enables are a pure function of the playing sfx's
    // `filters` byte, and that byte only changes when the note does -- but they
    // were re-derived from two divisions and four selects on every
    // channel-sample, which measured 91 cycles of every one. Memo per channel,
    // keyed on the byte. 0x100 cannot occur in a uint8_t, so the first
    // channel-sample of every fill always decodes.
    struct FilterDecode {
        int key;
        fixed16_t reverb1, reverb2, damp1, damp2;
    };
    FilterDecode filterMemo[4];
    for (int chan = 0; chan < 4; ++chan) filterMemo[chan].key = 0x100;

    // A channel with nothing playing and no fade left reaches an exact fixed
    // point after a single pass through the loop below, and then repeats that
    // pass 447 more times per buffer for no effect. update_sfx_state_fixed
    // returns immediately on `sfx == -1`, so `new_synth` keeps the zeros its
    // constructor gave it apart from the three fields carried over from
    // last_synth; volume is then 0 so no sample is generated; the harsh-change
    // test compares zero against zero and cannot fire; and last_synth and
    // last_main_* already hold exactly what the pass would write. The one
    // thing that can keep happening is draining old samples out of the reverb
    // ring. reverb_silence tracks that separately; once a whole ring is known
    // zero, the fast path skips the write as well.
    //
    // `settled` is deliberately fill-local rather than a new field on the
    // channel: the first sample of each buffer runs the full path for every
    // idle channel, which costs 4 channel-samples out of 1,792 and means there
    // is no extra state to keep coherent across fills or through a save.
    // lootslime holds all four channels idle permanently and was paying the
    // full ~280 cycles per channel-sample for it.
    bool settled[4] = {false, false, false, false};
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    bool rspEligibleRun[4] = {false, false, false, false};
#endif

    for (size_t base = 0; base < size; ){
    size_t chunk_len = std::min(kAudioChunk, size - base);
#if defined(__N64__)
    // Complete the previous chunk's queued oscillator run once, before its
    // samples are needed. The wait overlaps the prior fused effect command
    // and all CPU work between queue and this boundary.
#if defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
    for (int chan = 0; chan < 4; ++chan) {
        if (s_rspWavePrefetchPending[chan]) {
            s_rspWaveCacheValid[chan] = n64_audio_rsp_wait_waveform(
                chan, s_rspWaveCache[chan], kRspWaveCacheSamples);
            s_rspWavePrefetchPending[chan] = false;
            s_rspWaveCachePos[chan] = 0;
        }
    }
#endif
#if defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
    bool rspChunkEligible[4] = {true, true, true, true};
#endif
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    N64AudioRspOscillatorLane rspOscLanes[4] = {};
    N64AudioRspOscillatorVariableLane rspOscVariable[4];
    uint8_t rspOscEligibleMask = 0;
    int rspOscNote[4] = {-1, -1, -1, -1};
    fixed16_t rspOscExpectedPhi[4] = {};
    bool rspOscBulkRun[4] = {false, false, false, false};
    int rspOscEffectLane = -1;
    N64AudioRspOscillatorEffects rspOscEffects = {};
#endif
    chunk_len = std::min(chunk_len, n64_audio_rsp_chunk_limit());
    N64AudioRspChunk rsp_chunk =
        n64_audio_rsp_begin_chunk(damp_f1, damp_f2);
#endif

    for (size_t k = 0; k < chunk_len; ++k){
        AUDIO_STAGE_SAMPLE(base + k);
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        // One warm-cache observation per sampled output sample. Choosing the
        // first active channel makes the probe useful for carts that do not
        // happen to use channel 3, without letting its own cache footprint
        // contaminate another measured channel in the same sample.
        bool warmProbeTaken = false;
#endif

        bool is_pause = _memory->drawState.soundPauseState == 1;
        fixed16_t music_master_gain = static_music_master_gain;

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS)
        // The music clock is global, even though the historical sample-major
        // loop advanced it while visiting channel zero. Keep that exact
        // ordering, but do it before the channel loop so an event-owned lane
        // can skip its complete per-sample channel visit below. A pattern
        // boundary still relaunches/stops the channels before any of them are
        // examined for this sample, just as the old channel-zero block did.
        if (_audioStateFixed._musicChannel.pattern != -1 && !is_pause)
        {
            musicChannel_fixed &music = _audioStateFixed._musicChannel;
            music.offset += music_offset_step;

            bool fade_ended = false;
            if (music.fade_volume_step != 0) {
                music.fade_volume += music_fade_step;
                music.fade_volume =
                    fixed16_clamp(music.fade_volume, 0, FIXED16_ONE);
                if (music.fade_volume_step < 0 && music.fade_volume <= 0) {
                    set_music_pattern_fixed(-1);
                    fade_ended = true;
                }
            }

            if (!fade_ended && music.offset >= music.length)
            {
                int16_t next_pattern = music.pattern + 1;
                int16_t next_count = music.count + 1;
                if (_memory->songs[music.pattern].getStop())
                {
                    next_pattern = -1;
                    next_count = -1;
                }
                else if (_memory->songs[music.pattern].getLoop())
                    while (--next_pattern > 0
                           && !_memory->songs[next_pattern].getStart())
                        ;

                music.count = next_count;
                set_music_pattern_fixed(next_pattern);
            }
        }
        if (music_gain_changes) {
            music_master_gain = fixed16_mul(
                _audioStateFixed._musicChannel.fade_volume,
                _audioStateFixed._musicChannel.volume_music);
        }
#endif

        for (int chan = 0; chan < 4; ++chan) {
            AUDIO_STAGE_BEGIN();
            ChannelFillConst const &cc = chanConst[chan];
            int32_t rate_denom = cc.rate_denom;

            sfxChannel_fixed& channel_state = _audioStateFixed._sfxChannels[chan];

            // Advance music using the first channel. The whole-fill event
            // path performs this before the channel loop so steady lanes can
            // leave the loop altogether after their boundary event.
#if !defined(__N64__) || !defined(FAKE08_AUDIO_RSP_EVENTS)
            if (chan == 0 && _audioStateFixed._musicChannel.pattern != -1 && !is_pause)
            {
                // Speed 1 is exactly this channel's 22050/183 advance, so the
                // memo above already covers it -- no divides needed here either.
                musicChannel_fixed &music = _audioStateFixed._musicChannel;
                music.offset += music_offset_step;

                // A normal song has no master fade, but this used to execute
                // a signed 64-bit divide by 22050 for every output sample
                // anyway -- even though 0 / 22050 can only be zero. VR4300
                // ddiv is roughly 69 cycles, making this dead calculation a
                // visible fraction of a music-heavy fill. Keep the exact
                // per-sample ramp when a fade is actually active.
                bool fade_ended = false;
                if (music.fade_volume_step != 0) {
                    music.fade_volume += music_fade_step;
                    music.fade_volume =
                        fixed16_clamp(music.fade_volume, 0, FIXED16_ONE);
                    if (music.fade_volume_step < 0
                        && music.fade_volume <= 0) {
                        set_music_pattern_fixed(-1);
                        fade_ended = true;
                    }
                }

                if (!fade_ended && music.offset >= music.length)
                {
                    int16_t next_pattern = music.pattern + 1;
                    int16_t next_count = music.count + 1;
                    if (_memory->songs[music.pattern].getStop())
                    {
                        next_pattern = -1;
                        next_count = -1;
                    }
                    else if (_memory->songs[music.pattern].getLoop())
                        while (--next_pattern > 0 && !_memory->songs[next_pattern].getStart())
                            ;

                    music.count = next_count;
                    set_music_pattern_fixed(next_pattern);
                }
            }
            if (chan == 0 && music_gain_changes) {
                music_master_gain = fixed16_mul(
                    _audioStateFixed._musicChannel.fade_volume,
                    _audioStateFixed._musicChannel.volume_music);
            }
#endif

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS) \
    && !defined(FAKE08_AUDIO_STRESS)
            // k=0 resolved this lane's note, advanced its complete steady
            // state run, and staged the invariant effect gains for the rest
            // of the chunk. The event descriptor now owns its samples. There
            // is no channel-local work left until the next control boundary;
            // in particular, re-entering the selection/fade/filter code was
            // the dominant CPU cost after oscillator migration.
            if (k != 0 && rspOscBulkRun[chan]
                && g_n64AudioRspEventState == 1) {
                ++s_rspOscFrontFastSamples;
                continue;
            }
#endif

            // if no sfx is playing and there is a music sfx stored
            if (channel_state.main_sfx.sfx == -1 && channel_state.sfx_music != -1 && !is_pause)
            {
                int const index = channel_state.sfx_music;
                assert(index >= 0 && index < 64);
                struct sfx const& sfx_data = _memory->sfx[index];

                // compute offset to start the sfx to
                bool want_play = true;
                int const speed = std::max(1, (int)sfx_data.speed);
                fixed16_t new_offset = fixed16_div_int(_audioStateFixed._musicChannel.offset, speed);

                fixed16_t const loop_range = fixed16_from_int(sfx_data.loopRangeEnd - sfx_data.loopRangeStart);
                if (loop_range > 0 && channel_state.can_loop)
                {
                    if (new_offset > fixed16_from_int(sfx_data.loopRangeStart))
                        new_offset = fixed16_fmod(new_offset - fixed16_from_int(sfx_data.loopRangeStart), loop_range) + fixed16_from_int(sfx_data.loopRangeStart);
                }
                else
                {
                    if (new_offset > fixed16_from_int(32))
                        want_play = false;
                }

                if (want_play)
                {
                    launch_sfx_fixed(index, chan, new_offset, 0, true);
                }
                channel_state.sfx_music = -1;
            }

            AUDIO_STAGE_MARK(st_music);

            z8::fixed_synth_param& last_synth = channel_state.last_synth;
            bool channel_idle = false;
            fixed16_t value = 0;
            fixed16_t chan_reverb1_value, chan_reverb2_value;
            fixed16_t chan_damp1_value, chan_damp2_value;
            FilterDecode &fm = filterMemo[chan];
            bool state_fast = false;

#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL) \
    && !defined(FAKE08_AUDIO_STRESS)
            // The first sample already committed this lane's complete state,
            // oscillator descriptor and invariant effect gains. Keep the
            // music clock and stored-music pickup above, then join the normal
            // shared hw-effect/staging epilogue below. This keeps the shortcut
            // small enough not to evict the VM/audio loop from the 4 KiB I$.
            if (k != 0 && rspOscBulkRun[chan]
                && rspOscEffectLane == chan
                && g_n64AudioRspEffectSidecar == 1
                && g_n64AudioRspEarlyLane == 1) {
                chan_reverb1_value = rspOscEffects.reverb1;
                chan_reverb2_value = rspOscEffects.reverb2;
                chan_damp1_value = rspOscEffects.damp1;
                chan_damp2_value = rspOscEffects.damp2;
                ++s_rspOscFrontFastSamples;
                goto rspOscEffectsDecoded;
            }
#endif

            // See `settled` above for why this is exact. Evaluated here rather
            // than at the top of the channel so it sees the result of the music
            // pickup block: if that just launched an sfx, the channel is busy.
            //
            // The channel-0 term is REDUNDANT and kept only because it makes the
            // predicate mean what it says -- "this channel has nothing left to
            // do". The music clock advance and the music pickup both sit above
            // this test, outside the branch below, so they keep running for
            // channel 0 whichever path it takes; and a channel reaching here
            // with pattern != -1 has sfx == -1 anyway, so the skipped work would
            // have done nothing. Deleting the term changes no output, which is
            // why no fixture in test/audiotests.cpp can tell it apart -- do not
            // read its presence as evidence that the clock depends on it.
            channel_idle =
                channel_state.main_sfx.sfx == -1 &&
                channel_state.sfx_music == -1 &&
                channel_state.fade <= 0 &&
                !(chan == 0 && _audioStateFixed._musicChannel.pattern != -1);

#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL) \
    && !defined(FAKE08_AUDIO_STRESS)
            if (rspOscBulkRun[chan]
                && g_n64AudioRspFrontFast == 1) {
                // k=0 decoded this steady lane's invariant effect byte and
                // committed the complete oscillator descriptor. Later samples
                // need only copy those four effect gains into the RSP staging
                // planes; re-running synth selection, fade tests, filter-key
                // validation and placeholder oscillator decisions cannot
                // change any state or output.
                chan_reverb1_value = fm.reverb1;
                chan_reverb2_value = fm.reverb2;
                chan_damp1_value = fm.damp1;
                chan_damp2_value = fm.damp2;
                AUDIO_PROBE_MARK(px_decode);

                if (cc.force_reverb1) chan_reverb1_value = FIXED16_ONE;
                if (cc.force_reverb2) chan_reverb2_value = FIXED16_ONE;
                if (cc.force_damp1) chan_damp1_value = FIXED16_ONE;
                if (cc.force_damp2) chan_damp2_value = FIXED16_ONE;
                AUDIO_PROBE_MARK(px_hwfx);
                AUDIO_STAGE_MARK(st_fx);

#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                uint8_t const inst = last_synth.instrument;
                s_audioStageProfile.rspEligible[inst]++;
                if (inst == z8::synth::INST_ORGAN) {
                    if (last_synth.filters & 0x4)
                        s_audioStageProfile.rspOrganBuzz++;
                    else
                        s_audioStageProfile.rspOrganPlain++;
                }
                if (!rspEligibleRun[chan]) {
                    s_audioStageProfile.rspEligibleSegments++;
                    rspEligibleRun[chan] = true;
                }
#endif
                ++s_rspOscFrontFastSamples;
                settled[chan] = false;
            } else
#endif
            if (channel_idle && settled[chan]) {
#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
                s_rspWaveCacheValid[chan] = false;
                rspChunkEligible[chan] = false;
#endif
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                rspEligibleRun[chan] = false;
#endif
                // A settled idle channel has last_synth.filters == 0, so the
                // memoised decode would only hand back four zeros; the hardware
                // registers are the sole remaining way to force a pass on.
                //
                // This path also leaves last_main_instrument and last_main_key
                // holding whatever the settling pass left, where the full path
                // would keep rewriting them. That is safe twice over: they are
                // read only by the restart_custom test below, whose value is
                // used only when volume > 0, and launch_sfx_fixed resets both to
                // 0xff before this channel can play again. If restart_custom
                // ever grows a second reader, revisit this.
                chan_reverb1_value = cc.force_reverb1 ? FIXED16_ONE : 0;
                chan_reverb2_value = cc.force_reverb2 ? FIXED16_ONE : 0;
                chan_damp1_value   = cc.force_damp1 ? FIXED16_ONE : 0;
                chan_damp2_value   = cc.force_damp2 ? FIXED16_ONE : 0;
                AUDIO_STAGE_MARK(st_fx);
            } else {
#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
            if (rspOscBulkRun[chan]) {
                // The first sample advanced this lane's remaining steady
                // state in one operation. Its descriptor already covers the
                // complete chunk, so the later samples need no CPU state call.
                state_fast = true;
            } else
#endif
            if (!is_pause && g_audioStateFast)
            {
                AUDIO_PROBE_MARK(st_pre);
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                bool const mainWasActive = channel_state.main_sfx.sfx >= 0;
#endif
                state_fast = advance_steady_sfx_fixed(
                    channel_state.main_sfx, last_synth,
                    channel_state.can_loop);
                AUDIO_MAIN_MARK(mainWasActive);
            }

            if (state_fast)
            {
                AUDIO_STAGE_MARK(st_custom);
#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
                // The state machine has already advanced phi for this sample.
                // Render a runway beginning at that exact phase, then keep
                // consuming it until the next boundary invalidates the cache.
                uint8_t const rspInst = last_synth.instrument;
                uint8_t const rspFilters = last_synth.filters;
                fixed16_t const rspDphi = channel_state.main_sfx.note_cache.phi_step;
                bool const rspSupported =
                    rspInst < z8::synth::INST_NOISE &&
                    filter_detune(rspFilters) == 0 &&
                    (rspFilters & ~uint8_t(0x4)) == 0;
                if (!rspSupported) {
                    s_rspWaveCacheValid[chan] = false;
                    rspChunkEligible[chan] = false;
                } else if (!s_rspWaveCacheValid[chan] ||
                           s_rspWaveCachePos[chan] >= kRspWaveCacheSamples ||
                           s_rspWaveCacheDphi[chan] != rspDphi ||
                           s_rspWaveCacheInstrument[chan] != rspInst ||
                           s_rspWaveCacheFilters[chan] != rspFilters) {
                    // A runway is queued at the end of the preceding chunk.
                    // If a boundary invalidated it, use the exact CPU oracle
                    // for this sample and let the next chunk re-prime it.
                    s_rspWaveCacheValid[chan] = false;
                    rspChunkEligible[chan] = false;
                }
                if (s_rspWaveCacheValid[chan]) {
                    fixed16_t const waveform =
                        s_rspWaveCache[chan][s_rspWaveCachePos[chan]++];
                    fixed16_t const volume = fixed16_mul(
                        last_synth.volume,
                        last_synth.is_music ? music_master_gain : sfx_master_gain);
                    value = fixed16_clamp(fixed16_mul(waveform, volume),
                                          -FIXED16_ONE, FIXED16_ONE);
                } else {
                    value = get_synth_sample_fixed(
                        last_synth,
                        last_synth.is_music
                            ? music_master_gain : sfx_master_gain);
                }
#elif defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
                // The state machine remains authoritative, but a steady
                // deterministic oscillator no longer needs to execute the
                // waveform on the VR4300.  A lane can stop partway through a
                // chunk; its descriptor run length makes the RSP preserve the
                // CPU fallback from that sample onward.
                uint8_t const rspInst = last_synth.instrument;
                uint8_t const rspFilters = last_synth.filters;
                fixed16_t const rspDphi =
                    channel_state.main_sfx.note_cache.phi_step;
                fixed16_t const rspGain = fixed16_mul(
                    last_synth.volume,
                    last_synth.is_music
                        ? music_master_gain : sfx_master_gain);
                bool rspOscSample = false;
                if (k == 0) {
                    bool rspEligible = false;
                    rspOscSample = plan_steady_lane(
                        chan, chunk_len, music_offset_step,
                        music_gain_changes, music_master_gain,
                        sfx_master_gain, rspOscLanes[chan],
                        rspEligible);
                    if (rspOscSample) {
                        if (rspEligible)
                            rspOscEligibleMask |= (uint8_t)(1u << chan);
                        rspOscNote[chan] =
                            channel_state.main_sfx.note_cache.note_id;
                        rspOscExpectedPhi[chan] =
                            rspOscLanes[chan].phi
                            + rspOscLanes[chan].dphi;
                        rspOscBulkRun[chan] =
                            rspOscLanes[chan].samples == chunk_len;
                    }
                } else if (rspOscBulkRun[chan]) {
                    rspOscSample = true;
                } else if (rspOscLanes[chan].samples == k
                               && channel_state.main_sfx.note_cache.note_id
                                      == rspOscNote[chan]
                               && rspDphi == rspOscLanes[chan].dphi
                               && rspGain == rspOscLanes[chan].gain
                               && rspInst == rspOscLanes[chan].instrument
                               && rspFilters == rspOscLanes[chan].filters
                               && last_synth.phi
                                      == rspOscExpectedPhi[chan]
                               && (rspInst != z8::synth::INST_SAW
                                   || (rspFilters & 0x4) == 0
                                   || ((last_synth.phi
                                          ^ rspOscLanes[chan].phi)
                                         & FIXED16_ONE) == 0)) {
                        ++rspOscLanes[chan].samples;
                        rspOscExpectedPhi[chan] += rspDphi;
                        rspOscSample = true;
                }
                if (rspOscSample) {
                    // Replaced in DMEM before reverb/filter/mix consume it.
                    value = 0;
                } else {
                    value = get_synth_sample_fixed(
                        last_synth,
                        last_synth.is_music
                            ? music_master_gain : sfx_master_gain);
                }
#else
                value = get_synth_sample_fixed(
                    last_synth,
                    last_synth.is_music
                        ? music_master_gain : sfx_master_gain);
#endif
                AUDIO_STAGE_MARK(synth);
                AUDIO_PROBE_MARK(px_harsh);
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                uint8_t const inst = last_synth.instrument;
                bool const rspEligible =
                    inst < z8::synth::INST_NOISE &&
                    filter_detune(last_synth.filters) == 0;
                if (rspEligible) {
                    s_audioStageProfile.rspEligible[inst]++;
                    if (inst == z8::synth::INST_ORGAN) {
                        if (last_synth.filters & 0x4)
                            s_audioStageProfile.rspOrganBuzz++;
                        else
                            s_audioStageProfile.rspOrganPlain++;
                    }
                    if (!rspEligibleRun[chan]) {
                        s_audioStageProfile.rspEligibleSegments++;
                        rspEligibleRun[chan] = true;
                    }
                } else {
                    rspEligibleRun[chan] = false;
                }
#endif
            }
            else
            {
#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
                if (k == 0) {
                    sfx_state_fixed const &main = channel_state.main_sfx;
                    sfx_note_cache const &memo = main.note_cache;
                    if (main.sfx < 0)
                        rsp_lane_reject(RspLaneReject::Idle, chunk_len);
                    else if (memo.custom) {
                        // Deferred until after the first scalar sample. A
                        // custom instrument can become one atomic span only
                        // after both its outer and nested SFX clocks have
                        // resolved their current notes.
                    }
                    else if (memo.fx != FX_NO_EFFECT)
                        rsp_lane_reject(RspLaneReject::Effect, chunk_len);
                    else
                        rsp_lane_reject(RspLaneReject::Transition, chunk_len);
                }
#endif
#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
                s_rspWaveCacheValid[chan] = false;
                rspChunkEligible[chan] = false;
#endif
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                rspEligibleRun[chan] = false;
#endif
                z8::fixed_synth_param new_synth;
                new_synth.phi = last_synth.phi;
                new_synth.last_advance = last_synth.last_advance;
                new_synth.last_sample = last_synth.last_sample;
                new_synth.noise_phi_delta = last_synth.noise_phi_delta;
                new_synth.noise_scale = last_synth.noise_scale;
                new_synth.noise_gain_key = last_synth.noise_gain_key;
                new_synth.noise_gain_term = last_synth.noise_gain_term;

                bool synth_params_steady = false;
                if (!is_pause)
                {
                    fixed16_t main_sfx_base_offset = channel_state.main_sfx.offset;
                    bool half_rate = cc.half_rate;
                    AUDIO_PROBE_MARK(st_pre);
                    // update main sfx
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
                    bool const mainWasActive = channel_state.main_sfx.sfx >= 0;
#endif
                    synth_params_steady = update_sfx_state_fixed(
                    channel_state.main_sfx, new_synth, FIXED16_ONE,
                    channel_state.length, channel_state.is_music,
                    channel_state.can_loop, half_rate, rate_denom);
                    AUDIO_MAIN_MARK(mainWasActive);

                    bool restart_custom = new_synth.instrument != channel_state.last_main_instrument ||
                                          new_synth.key != channel_state.last_main_key;
                    channel_state.last_main_instrument = new_synth.instrument;
                    channel_state.last_main_key = new_synth.key;

                    if (new_synth.volume > 0)
                    {
                        if (new_synth.custom)
                        {
                            // also need to restart if main_sfx loops (new offset is before base offset)
                            if (channel_state.main_sfx.offset < main_sfx_base_offset) restart_custom = true;
                            // also need to restart if custom_sfx.sfx == -1 (it has ended) and main_sfx.offset is changing integer
                            if (channel_state.custom_sfx.sfx == -1 &&
                                fixed16_to_int(main_sfx_base_offset) != fixed16_to_int(channel_state.main_sfx.offset))
                                restart_custom = true;

                            if (restart_custom)
                            {
                                channel_state.custom_sfx.sfx = new_synth.instrument;
                                channel_state.custom_sfx.offset = 0;
                                channel_state.custom_sfx.time = 0;
                            }
                            new_synth.phi = last_synth.phi;
                            fixed16_t const freq_base = key_to_freq_fixed(24); // C2
                            fixed16_t freq_factor = fixed16_div(new_synth.freq, freq_base);
                            fixed16_t main_sfx_volume = new_synth.volume;
                            validate_note_cache_identity(
                                channel_state.custom_sfx, freq_factor, 0,
                                false, half_rate, rate_denom);
                            update_sfx_state_fixed(channel_state.custom_sfx, new_synth, freq_factor, 0, false, true, half_rate, rate_denom);
                            new_synth.volume = fixed16_mul(new_synth.volume, main_sfx_volume);
                        }
                        AUDIO_STAGE_MARK(st_custom);
                        if (new_synth.instrument == z8::synth::INST_NOISE
                            && new_synth.volume != last_synth.volume) {
                            // PICO-8's noise pole and normalization move with note
                            // volume. Invalidate the derived terms only at a
                            // transition; steady notes keep the optimized hot path.
                            new_synth.noise_phi_delta = INT32_MIN;
                            new_synth.noise_gain_key = 0xff;
                        }
                        value = get_synth_sample_fixed(
                            new_synth,
                            new_synth.is_music
                                ? music_master_gain : sfx_master_gain);
                        AUDIO_STAGE_MARK(synth);
                    }
                }

                // detect harsh changes of states, and do a small fade
                bool volume_changed = false;
                bool instrument_changed = false;
                bool frequency_changed = false;
                if (!synth_params_steady) {
                    volume_changed =
                        fixed16_abs(new_synth.volume - last_synth.volume)
                            > fixed16_from_float(0.1f);
                    instrument_changed =
                        new_synth.instrument != last_synth.instrument;
                    if (!volume_changed && !instrument_changed
                        && new_synth.freq != last_synth.freq) {
                        fixed16_t const freq_threshold = fixed16_mul(
                            std::min(new_synth.freq, last_synth.freq),
                            fixed16_from_float(0.01f));
                        frequency_changed =
                            fixed16_abs(new_synth.freq - last_synth.freq)
                                > freq_threshold;
                    }
                }
                if (volume_changed || frequency_changed || instrument_changed)
                {
                    if (channel_state.fade <= 0) // avoid continuous fades, it messes with noise algo
                    {
                        channel_state.fade_synth = last_synth;
                    }
                    channel_state.fade = FIXED16_ONE;
                    // reset phi between notes so we don't get very big values that would lose precision
                    new_synth.phi = fixed16_frac(new_synth.phi);
                }
                last_synth = new_synth;
                AUDIO_PROBE_MARK(px_harsh);
            }

            if (fm.key != (int)last_synth.filters) {
                uint8_t const reverb = (last_synth.filters / 24) % 3;
                uint8_t const dampen = (last_synth.filters / 72) % 3;
                fm.key = last_synth.filters;
                fm.reverb1 = reverb == 1 ? FIXED16_ONE : 0;
                fm.reverb2 = reverb == 2 ? FIXED16_ONE : 0;
                fm.damp1 = dampen == 1 ? FIXED16_ONE : 0;
                fm.damp2 = dampen == 2 ? FIXED16_ONE : 0;
            }
            chan_reverb1_value = fm.reverb1;
            chan_reverb2_value = fm.reverb2;
            chan_damp1_value = fm.damp1;
            chan_damp2_value = fm.damp2;
            AUDIO_PROBE_MARK(px_decode);

#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL) \
    && !defined(FAKE08_AUDIO_STRESS)
            if (k == 0 && !rspOscBulkRun[chan]
                && channel_state.main_sfx.note_cache.custom) {
                bool rspEligible = false;
                bool planned = plan_custom_steady_lane(
                        chan, chunk_len, music_offset_step,
                        music_gain_changes, music_master_gain,
                        sfx_master_gain, rspOscLanes[chan],
                        rspEligible);
                if (!planned) {
                    planned = plan_custom_effect_lane(
                        chan, chunk_len, music_offset_step,
                        music_gain_changes, music_master_gain,
                        sfx_master_gain, rspOscLanes[chan],
                        rspOscVariable[chan], rspEligible);
                }
                if (planned) {
                    if (rspEligible)
                        rspOscEligibleMask |= (uint8_t)(1u << chan);
                    rspOscNote[chan] =
                        channel_state.main_sfx.note_cache.note_id;
                    rspOscExpectedPhi[chan] =
                        rspOscLanes[chan].phi
                        + rspOscLanes[chan].dphi;
                    rspOscBulkRun[chan] = true;
                    // The shared backend reconstructs CPU-owned custom spans
                    // or replaces RSP-owned spans before the fused tail sees
                    // this placeholder.
                    value = 0;
                } else {
                    rsp_lane_reject(RspLaneReject::Custom, chunk_len);
                }
            }
#endif

            if (channel_state.fade > 0)
            {
                channel_state.fade_synth.phi = channel_state.fade_synth.phi +
                    audio_div_positive(
                        channel_state.fade_synth.freq, (uint32_t)rate_denom);
                AUDIO_STAGE_MARK(st_fade);
                fixed16_t value_fade = get_synth_sample_fixed(
                    channel_state.fade_synth,
                    channel_state.fade_synth.is_music
                        ? music_master_gain : sfx_master_gain);
                AUDIO_STAGE_MARK(synth);

                value = fixed16_lerp(value, value_fade, channel_state.fade);

                // Also mix fade filter values
                uint8_t fade_reverb = (channel_state.fade_synth.filters / 24) % 3;
                uint8_t fade_dampen = (channel_state.fade_synth.filters / 72) % 3;
                chan_reverb1_value = fixed16_lerp(chan_reverb1_value, fade_reverb == 1 ? FIXED16_ONE : 0, channel_state.fade);
                chan_reverb2_value = fixed16_lerp(chan_reverb2_value, fade_reverb == 2 ? FIXED16_ONE : 0, channel_state.fade);
                chan_damp1_value = fixed16_lerp(chan_damp1_value, fade_dampen == 1 ? FIXED16_ONE : 0, channel_state.fade);
                chan_damp2_value = fixed16_lerp(chan_damp2_value, fade_dampen == 2 ? FIXED16_ONE : 0, channel_state.fade);

#if defined(FAKE08_AUDIO_FASTDIV_PROBE)
                channel_state.fade -= g_audioFastDiv
                    ? cc.fade_decay
                    : fixed16_div_int(fixed16_from_int(130), rate_denom);
#else
                channel_state.fade -= cc.fade_decay;
#endif
            }

#if defined(FAKE08_AUDIO_STRESS)
            // Debug workload, off unless -DFAKE08_AUDIO_STRESS is set.
            //
            // The bundled cart never turns dampening on, which means damp is 0
            // on every channel, which means the two biquads -- though they run
            // and carry state -- are a transparent passthrough:
            // lerp(in, filtered, 0) is in. Verifying the RSP path against the
            // CPU on that material says nothing at all about the filters, and
            // it hid exactly that: deliberately corrupting the filter state
            // produced zero mismatches over 10752 chunks, because no filter
            // output ever reached the mix.
            //
            // This forces both stages on, ramping per sample and offset per
            // channel, so the filters are load-bearing, every lane is
            // distinct, and the per-sample dampen path the fallback used to
            // exist for is the common case rather than a rarity.
            {
                fixed16_t const ramp = (fixed16_t)((base + k) & 0x3F) * (FIXED16_ONE / 64);
                chan_damp1_value = FIXED16_ONE - ramp;
                chan_damp2_value = (fixed16_t)(ramp / 2) + (fixed16_t)(chan * (FIXED16_ONE / 8));
            }
#endif

#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL) \
    && !defined(FAKE08_AUDIO_STRESS)
rspOscEffectsDecoded:
#endif
            AUDIO_PROBE_MARK(st_fx);

            // hw can force fx passes
            if (cc.force_reverb1) chan_reverb1_value = FIXED16_ONE;
            if (cc.force_reverb2) chan_reverb2_value = FIXED16_ONE;
            if (cc.force_damp1) chan_damp1_value = FIXED16_ONE;
            if (cc.force_damp2) chan_damp2_value = FIXED16_ONE;
            AUDIO_PROBE_MARK(px_hwfx);

            AUDIO_STAGE_MARK(st_fx);

#if defined(__N64__) && defined(FAKE08_AUDIO_RSP_EVENTS) \
    && !defined(FAKE08_AUDIO_STRESS)
            if (k == 0 && rspOscBulkRun[chan]
                && g_n64AudioRspEventState == 1) {
                // These gains cannot change inside a successful bulk run:
                // the note/filter byte is stable, fade is inactive, and the
                // hardware force bits were hoisted once per fill. Author the
                // compact planes contiguously now, then skip this lane's
                // remaining sample-major state visits above.
                for (size_t eventK = 1; eventK < chunk_len; ++eventK) {
                    n64_audio_rsp_stage_reverb(
                        rsp_chunk, eventK, chan,
                        chan_reverb1_value, chan_reverb2_value);
                    n64_audio_rsp_stage_damp(
                        rsp_chunk, eventK, chan,
                        chan_damp1_value, chan_damp2_value);
                }
            }
#endif

            // One full pass is all an idle channel needs; from here its state
            // cannot change until something starts playing again.
            settled[chan] = channel_idle;
            }

#if !defined(__N64__)
            bool const ring_is_clear =
                channel_state.reverb_silence
                    >= sfxChannel_fixed::kReverbRingSize;
            bool const skip_reverb_ring =
                channel_idle && settled[chan] && ring_is_clear
                && chan_reverb1_value <= 0 && chan_reverb2_value <= 0;
            if (!skip_reverb_ring) {
                // One ring, two taps (see sfxChannel_fixed). The long tap is
                // the entry about to be overwritten -- 732 samples old -- and
                // the short tap sits half a lap ahead of it.
                int const long_tap = channel_state.reverb_index;

                if (chan_reverb1_value > 0) {
                    int short_tap =
                        long_tap + sfxChannel_fixed::kReverbShortTap;
                    if (short_tap >= sfxChannel_fixed::kReverbRingSize)
                        short_tap -= sfxChannel_fixed::kReverbRingSize;
                    value += fixed16_mul(
                        chan_reverb1_value,
                        fixed16_mul(channel_state.reverb_ring[short_tap],
                                    fixed16_from_float(0.5f)));
                }
                if (chan_reverb2_value > 0)
                    value += fixed16_mul(
                        chan_reverb2_value,
                        fixed16_mul(channel_state.reverb_ring[long_tap],
                                    fixed16_from_float(0.5f)));

                channel_state.reverb_ring[long_tap] = value;
                if (++channel_state.reverb_index
                    == sfxChannel_fixed::kReverbRingSize)
                    channel_state.reverb_index = 0;

                if (value == 0 && chan_reverb1_value <= 0
                    && chan_reverb2_value <= 0) {
                    if (channel_state.reverb_silence
                        < sfxChannel_fixed::kReverbRingSize)
                        ++channel_state.reverb_silence;
                } else {
                    channel_state.reverb_silence = 0;
                }
            }
#endif
            AUDIO_STAGE_MARK(reverb);

#if defined(__N64__)
            if (s_audioStageSampling) {
                s_audioStageProfile.reverbOn +=
                    chan_reverb1_value > 0 || chan_reverb2_value > 0;
                s_audioStageProfile.dampOn +=
                    chan_damp1_value > 0 || chan_damp2_value > 0;
                s_audioStageProfile.fadeOn += channel_state.fade > 0;
            }
#endif

            // End of the front half. Everything past this point is a pure
            // sink -- see the chunking comment above -- so it is staged and
            // run in a second pass over the chunk.
#if defined(__N64__)
#if defined(FAKE08_AUDIO_OSC_KERNEL)
            bool const constantEffectSample =
#if defined(FAKE08_AUDIO_RSP_EVENTS)
                false;
#else
                rspOscBulkRun[chan] && k != 0
                && (rspOscEffectLane == chan);
#endif
            if (!constantEffectSample) {
#endif
                n64_audio_rsp_stage_set(rsp_chunk.value, k, chan, value);
                n64_audio_rsp_stage_reverb(
                    rsp_chunk, k, chan,
                    chan_reverb1_value, chan_reverb2_value);
                n64_audio_rsp_stage_damp(
                    rsp_chunk, k, chan,
                    chan_damp1_value, chan_damp2_value);
#if defined(FAKE08_AUDIO_OSC_KERNEL)
            }
            if (k == 0 && rspOscBulkRun[chan]
#if defined(FAKE08_AUDIO_RSP_EVENTS)
                && false
#endif
                && rspOscEffectLane < 0
                && g_n64AudioRspEffectSidecar == 1) {
                rspOscEffectLane = chan;
                rspOscEffects = {
                    chan_reverb1_value, chan_reverb2_value,
                    chan_damp1_value, chan_damp2_value
                };
            }
#endif
#else
            stage_value[k][chan] = value;
            stage_damp1[k][chan] = chan_damp1_value;
            stage_damp2[k][chan] = chan_damp2_value;
#endif
            AUDIO_STAGE_MARK(stage);

#if defined(FAKE08_AUDIO_DETAIL_PROBE)
            // What st_main is actually made of. In situ it is one call made
            // with whatever the rest of the channel loop left in the caches;
            // here the same call runs eight more times over a scratch copy, so
            // by the second one every line it touches is already resident. The
            // gap between `warm` and st_main is stall, not work -- and which of
            // the two it is decides whether the fix is fewer instructions or a
            // smaller working set.
            //
            // The probe is after the final stage mark, so its deliberately
            // intrusive work is not charged to staging or to the next channel.
            if (s_audioStageSampling && !warmProbeTaken
                && channel_state.main_sfx.sfx >= 0) {
                warmProbeTaken = true;
                static sfx_state_fixed probe_sfx;
                static z8::fixed_synth_param probe_synth;
                probe_sfx = channel_state.main_sfx;
                // last_synth, not new_synth: the copy at the end of the slow
                // path just made them equal, and new_synth is scoped to that
                // path now that idle channels skip it entirely.
                probe_synth = last_synth;
                bool const probe_half = _memory->hwState.half_rate & (1 << (chan + 4));
                int const note_before = probe_sfx.note_cache.note_id;
                // Untimed: faults in the scratch copy and the callee's code.
                update_sfx_state_fixed(probe_sfx, probe_synth, FIXED16_ONE,
                                       channel_state.length, channel_state.is_music,
                                       channel_state.can_loop, probe_half, rate_denom);
                uint32_t const probe_start = TICKS_READ();
                for (int r = 0; r < 8; ++r)
                    update_sfx_state_fixed(probe_sfx, probe_synth, FIXED16_ONE,
                                           channel_state.length, channel_state.is_music,
                                           channel_state.can_loop, probe_half, rate_denom);
                uint32_t const probe_ticks = TICKS_READ() - probe_start;
                // Discard the run if it crossed a note boundary or ran the sfx
                // out: either takes a different path than the one in situ took.
                if (probe_sfx.sfx >= 0 && probe_sfx.note_cache.note_id == note_before) {
                    s_audioStageProfile.warm += probe_ticks;
                    s_audioStageProfile.warmCalls += 8;
                }
            }
#endif
        }
    }

    // --- back half: dampen -> clamp/scale -> distort -> mix ---------------
#if defined(__N64__)
    // Entirely on the RSP, with no fallback -- it covers every case the CPU
    // loop below does. That loop stays as the portable implementation (and as
    // the reference the host suite diffs against), it just never runs here.
#if defined(FAKE08_AUDIO_OSC_KERNEL)
    unsigned rspOscFullCandidates = 0;
    for (int chan = 0; chan < 4; ++chan) {
        uint8_t const samples = rspOscLanes[chan].samples;
        if (samples == 0) continue;
        if ((rspOscEligibleMask & (uint8_t)(1u << chan)) == 0) {
            ++s_cpuSteadyLanes;
            s_cpuSteadySamples += samples;
            continue;
        }
        ++s_rspOscCandidateLanes;
        s_rspOscCandidateSamples += samples;
        if (samples == chunk_len) {
            ++rspOscFullCandidates;
        } else {
            ++s_rspOscShortLanes;
            s_rspOscShortSamples += samples;
        }
    }
    ++s_rspOscMultiplicity[rspOscFullCandidates];
    if (rspOscFullCandidates > 1) {
        s_rspOscContendedLanes += rspOscFullCandidates - 1;
        s_rspOscContendedSamples +=
            (rspOscFullCandidates - 1) * chunk_len;
    }
    N64AudioRspOscillatorStageResult const oscillatorStage =
        n64_audio_rsp_prepare_oscillator_stage(
            rspOscLanes, chunk_len, rspOscEligibleMask, rsp_chunk,
            rspOscEffectLane,
            rspOscEffectLane >= 0 ? &rspOscEffects : nullptr,
            rspOscVariable);
    bool const useOscillatorStage = oscillatorStage.queued;
    if (oscillatorStage.queued) {
        ++s_rspOscKernelChunks;
        s_rspOscKernelLanes += oscillatorStage.lanes;
        s_rspOscKernelSamples += oscillatorStage.samples;
    }
 #else
    bool const useOscillatorStage = false;
 #endif
    n64_audio_rsp_submit_chunk(rsp_chunk, chunk_len, distort_a, distort_b,
                               &buffer[base], useOscillatorStage);
#if defined(FAKE08_AUDIO_RSP_OSC) && !defined(FAKE08_AUDIO_OSC_KERNEL)
    // Queue the next oscillator run after the effect command. It executes in
    // parallel with the following chunk's CPU state work and is consumed at
    // that chunk's boundary with one shared sync per channel that is active.
    for (int chan = 0; chan < 4; ++chan) {
        if (!rspChunkEligible[chan] || s_rspWavePrefetchPending[chan])
            continue;
        // A 256-sample runway covers eight 32-sample effect chunks. Do not
        // replace a healthy runway every chunk: that floods the RSP command
        // stream and needlessly evicts the VM/state working set from D-cache.
        if (s_rspWaveCacheValid[chan] &&
            s_rspWaveCachePos[chan] < kRspWaveCacheSamples - kAudioChunk)
            continue;
        sfxChannel_fixed const &channel = _audioStateFixed._sfxChannels[chan];
        z8::fixed_synth_param const &synth = channel.last_synth;
        fixed16_t const dphi = channel.main_sfx.note_cache.phi_step;
        if (n64_audio_rsp_queue_waveform(
                chan, synth.phi + dphi, dphi, synth.instrument, synth.filters,
                kRspWaveCacheSamples)) {
            s_rspWavePrefetchPending[chan] = true;
            s_rspWaveCacheDphi[chan] = dphi;
            s_rspWaveCacheInstrument[chan] = synth.instrument;
            s_rspWaveCacheFilters[chan] = synth.filters;
        }
    }
#endif
#else
    for (size_t k = 0; k < chunk_len; ++k){
        AUDIO_STAGE_SAMPLE(base + k);
        // Unlike the per-channel `value` below (a normalized [-1,1]-ish
        // fixed16_t), channel_mix sums already-int16-scaled samples from up
        // to 4 channels (~±131000), which overflows fixed16_t's ~±32768
        // integer range -- so this stays a plain integer accumulator, same
        // as the float path's channel_mix holding post-scale values.
        int32_t channel_mix = 0;

        for (int chan = 0; chan < 4; ++chan) {
            AUDIO_STAGE_RESUME();
            sfxChannel& shared_filters = _audioState._sfxChannels[chan];
            fixed16_t value = stage_value[k][chan];
            fixed16_t const chan_damp1_value = stage_damp1[k][chan];
            fixed16_t const chan_damp2_value = stage_damp2[k][chan];

            fixed16_t value_damp1 = shared_filters.damp1.run_fixed(value);
            if (chan_damp1_value > 0) value = fixed16_lerp(value, value_damp1, chan_damp1_value);

            fixed16_t value_damp2 = shared_filters.damp2.run_fixed(value);
            if (chan_damp2_value > 0) value = fixed16_lerp(value, value_damp2, chan_damp2_value);
            AUDIO_STAGE_MARK(filter);

            fixed16_t value_clamped = fixed16_clamp(value, fixed16_from_float(-0.99f), fixed16_from_float(0.99f));
            int16_t chan_sample = (int16_t)fixed16_trunc(fixed16_mul(fixed16_from_int(32767), value_clamped));

            // Apply hardware distort
            // Both variants are pure bitmasks in real PICO-8 -- they clear
            // low precision bits and leave the sample where it is. They do NOT
            // rescale the quantized value back toward full scale, which is
            // what this code used to do (/0x1000 * 0x1249); that made the
            // effect louder as well as crunchier, and in the second variant it
            // overflowed int16 and flipped sign on loud bass.
            //
            // Verified against PICO-8 0.2.7 by recording its own audio output
            // (extcmd("audio_rec")) from a full-volume sawtooth and reading the
            // sample values back: variant A produced exactly {0, +-4096, +-8192}
            // and variant B produced values of the form (top nibble | 0..7).
            // The old formula would have produced multiples of 4681, which
            // appear nowhere in the recordings -- nor does the constant 0x1249
            // appear anywhere in the PICO-8 binary.
            if (distort_a & (1 << chan))
            {
                // Sign-magnitude: masks the magnitude, so the result can never
                // grow. A plain AND would round away from zero for negatives
                // and can *increase* magnitude -- the recording rules that out,
                // since this variant never reached the -12288 that the plain-AND
                // variant below does on the same input.
                int32_t mag = chan_sample < 0 ? -(int32_t)chan_sample : (int32_t)chan_sample;
                mag &= 0xf000;
                chan_sample = (int16_t)(chan_sample < 0 ? -mag : mag);
            }
            else if (distort_b & (1 << chan))
            {
                // Plain AND, deliberately not sign-aware -- that asymmetry is
                // the difference between the two variants.
                chan_sample = (int16_t)(chan_sample & 0xf007);
            }
            channel_mix += chan_sample;
            AUDIO_STAGE_MARK(state);
        }

        int32_t const sample = std::clamp<int32_t>(channel_mix, -32767, 32767);

        //buffer is stereo, so just send the mono sample to both channels
        buffer[base + k] = ((uint32_t)(uint16_t)sample << 16) | ((uint16_t)sample);
    }
#endif

    base += chunk_len;
    } // chunk

#if defined(__N64__)
    // Wait for any chunks still in flight and write the RSP-side filter state
    // back, so the next fill (and the float engine, which shares these filter
    // objects) sees it.
    n64_audio_rsp_fill_end(damp_f1, damp_f2);

#if defined(FAKE08_AUDIO_ARESPROF)
    {
        static uint64_t cycles = 0, insns = 0, iHits = 0, iMisses = 0;
        static uint64_t dMisses = 0;
        static uint32_t fills = 0;
        cycles += emux_prof_read(-1, EMUX_PROF_CYCLES) - aresCyclesStart;
        insns += emux_prof_read(-1, EMUX_PROF_INSNS) - aresInsnsStart;
        iHits += emux_prof_read(-1, EMUX_PROF_ICACHE_HITS) - aresIHitsStart;
        iMisses += emux_prof_read(-1, EMUX_PROF_ICACHE_MISSES) - aresIMissStart;
        dMisses += emux_prof_read(-1, EMUX_PROF_DCACHE_MISSES) - aresDMissStart;
        if (++fills >= 256) {
            // Some ares builds expose EMUX_PROF_INSNS but return zero. I-cache
            // fetches remain a useful retired-work cross-check in those builds.
            debugf("audio aresprof/fill: cyc=%llu insn=%llu ifetch=%llu ic-miss=%llu dc-miss=%llu\n",
                (unsigned long long)(cycles / fills),
                (unsigned long long)(insns / fills),
                (unsigned long long)((iHits + iMisses) / fills),
                (unsigned long long)(iMisses / fills),
                (unsigned long long)(dMisses / fills));
            cycles = insns = iHits = iMisses = dMisses = 0;
            fills = 0;
        }
    }
#endif

    n64_audio_fill_profile_end(fillStart, size);
#endif
}

// The common active-note case needs only three state writes. The note memo
// already contains the invariant oscillator parameters, and last_synth still
// contains those same parameters plus the waveform's evolving history. Keep
// this deliberately small and out of FillAudioBufferFixed: the VR4300's
// direct-mapped I$ punishes growing the already-large fill loop, while calling
// the general updater here repeats a full synth-param construction/copy for
// hundreds of samples between note boundaries.
//
// This is a member rather than a file-local helper because GCC groups local
// functions ahead of the public Audio methods. That shifted the established
// updater and synth-helper I$ colors by this 0xe0-byte body. Member ordering
// leaves both intact; the linker contract locks this helper and the following
// fill loop at their replay-validated colors.
//
// Every condition that can change observable state falls back to the general
// updater: note/end/loop boundaries, effects, custom instruments, silence,
// and an invalidated memo. That makes this path bit-identical, not an audio
// approximation.
__attribute__((noinline))
bool Audio::advance_steady_sfx_fixed(sfx_state_fixed& cur_sfx,
                                     z8::fixed_synth_param& synth,
                                     bool can_loop)
{
    if (cur_sfx.sfx < 0)
        return false;

    sfx_note_cache const& memo = cur_sfx.note_cache;
    fixed16_t const offset = cur_sfx.offset;
    int const note_id = fixed16_to_int(offset);
    if (!memo.valid || memo.note_id != note_id
        || memo.fx != FX_NO_EFFECT || memo.custom
        || memo.base_volume <= 0)
        return false;

    fixed16_t const next_offset = offset + memo.offset_per_frame;
    fixed16_t const next_time = cur_sfx.time + memo.offset_per_frame;

    // The general path records prev_key/prev_vol at a note boundary, wraps
    // loops, and stops the SFX at its end. Let it own each of those rare
    // samples rather than duplicating their state machine here.
    if (fixed16_to_int(next_offset) != note_id
        || (can_loop && memo.loop_range > 0 && next_offset >= memo.loop_end)
        || (memo.has_end && next_time >= memo.end_time))
        return false;

    cur_sfx.offset = next_offset;
    cur_sfx.time = next_time;
    synth.phi += memo.phi_step;
    return true;
}

#if defined(__N64__) && defined(FAKE08_AUDIO_OSC_KERNEL)
// Advance the already-validated remainder of one steady oscillator run. This
// is deliberately a sibling of the one-sample helper rather than code in the
// fill loop: it executes once per RSP chunk and does not expand the hot loop's
// direct-mapped I-cache footprint. All checks happen before the three writes,
// so a boundary rejection leaves the authoritative state untouched.
__attribute__((noinline))
bool Audio::advance_steady_sfx_run_fixed(sfx_state_fixed& cur_sfx,
                                         z8::fixed_synth_param& synth,
                                         bool can_loop,
                                         size_t samples)
{
    if (samples == 0 || cur_sfx.sfx < 0)
        return samples == 0;

    sfx_note_cache const& memo = cur_sfx.note_cache;
    fixed16_t const offset = cur_sfx.offset;
    int const note_id = fixed16_to_int(offset);
    if (!memo.valid || memo.note_id != note_id
        || memo.fx != FX_NO_EFFECT || memo.custom
        || memo.base_volume <= 0)
        return false;

    // Unsigned arithmetic spells out the wrap semantics of the existing
    // repeated fixed-point additions without invoking signed-overflow UB.
    uint32_t const count = (uint32_t)samples;
    fixed16_t const next_offset = (fixed16_t)(
        (uint32_t)offset + (uint32_t)memo.offset_per_frame * count);
    fixed16_t const next_time = (fixed16_t)(
        (uint32_t)cur_sfx.time + (uint32_t)memo.offset_per_frame * count);

    if (fixed16_to_int(next_offset) != note_id
        || (can_loop && memo.loop_range > 0 && next_offset >= memo.loop_end)
        || (memo.has_end && next_time >= memo.end_time))
        return false;

    cur_sfx.offset = next_offset;
    cur_sfx.time = next_time;
    synth.phi = (fixed16_t)(
        (uint32_t)synth.phi + (uint32_t)memo.phi_step * count);
    return true;
}

// Convert one already-advanced steady channel into a chunk descriptor. This is
// the boundary between the portable PICO-8 sequencer and the N64 execution
// backend: the caller has committed exactly one semantic sample; this helper
// may commit the remaining samples only when every note/music/buzz boundary is
// proven to lie beyond the chunk.
//
// It is deliberately out of line. Carts call it at most once per
// channel/chunk, instead of carrying the complete admission and bulk-advance
// machinery in FillAudioBufferFixed's direct-mapped I$ body.
__attribute__((noinline))
bool Audio::plan_steady_lane(
    int channel, size_t samples, fixed16_t music_offset_step,
    bool music_gain_changes, fixed16_t music_master_gain,
    fixed16_t sfx_master_gain, N64AudioRspOscillatorLane& lane,
    bool& rsp_eligible)
{
    sfxChannel_fixed &channelState =
        _audioStateFixed._sfxChannels[channel];
    z8::fixed_synth_param &synth = channelState.last_synth;
    uint8_t const instrument = synth.instrument;
    uint8_t const filters = synth.filters;
    rsp_eligible = false;

    if (channelState.fade > 0) {
        rsp_lane_reject(RspLaneReject::Fade, samples);
        return false;
    }
    // Noise mutates PRNG/filter history and phaser needs a second oscillator;
    // they remain sample-owned. Every other built-in is a pure function of
    // phase and can use the shared span descriptor even when the CPU is the
    // selected renderer.
    if (filter_detune(filters) != 0) {
        rsp_lane_reject(RspLaneReject::Detune, samples);
        return false;
    }
    if (instrument >= z8::synth::INST_NOISE) {
        rsp_lane_reject(RspLaneReject::Instrument, samples);
        return false;
    }
    rsp_eligible = rsp_osc_kernel_supported_zero_detune(
        instrument, filters);

    fixed16_t const dphi = channelState.main_sfx.note_cache.phi_step;
    lane.phi = synth.phi;
    lane.dphi = dphi;
    lane.gain = fixed16_mul(
        synth.volume,
        synth.is_music ? music_master_gain : sfx_master_gain);
    lane.instrument = instrument;
    lane.filters = filters;
    lane.samples = 1;

    if (samples <= 1)
        return true;

    if (synth.is_music && music_gain_changes) {
        rsp_lane_reject(RspLaneReject::MusicGain, samples - 1);
        return true;
    }

    // SAW buzz uses the unwrapped two-cycle phase bit. A single descriptor
    // cannot cross that boundary because the current kernel carries only its
    // starting cycle. Other supported waveforms depend on fractional phase.
    if (rsp_eligible && instrument == z8::synth::INST_SAW
        && (filters & 0x4) != 0) {
        uint32_t phi = (uint32_t)synth.phi;
        uint32_t const startPhi = phi;
        uint32_t const step = (uint32_t)dphi;
        for (size_t sample = 1; sample < samples; ++sample) {
            phi += step;
            if (((phi ^ startPhi) & (uint32_t)FIXED16_ONE) != 0) {
                rsp_lane_reject(RspLaneReject::BuzzBoundary, samples - 1);
                // The CPU span renderer carries full phase and can cross this
                // boundary exactly. Keep the state bulk advance; only decline
                // the RSP backend for this chunk.
                rsp_eligible = false;
                break;
            }
        }
    }

    // A pattern boundary can stop and relaunch every music channel. Never
    // pre-advance a lane over the sample on which that global event fires.
    if (channelState.is_music
        && _audioStateFixed._musicChannel.pattern >= 0
        && (fixed16_t)(
            (uint32_t)_audioStateFixed._musicChannel.offset
            + (uint32_t)music_offset_step * (uint32_t)(samples - 1))
            >= _audioStateFixed._musicChannel.length) {
        rsp_lane_reject(RspLaneReject::MusicBoundary, samples - 1);
        return true;
    }

    if (g_n64AudioRspBulkAdvance != 1)
        return true;

    if (!advance_steady_sfx_run_fixed(
            channelState.main_sfx, synth, channelState.can_loop,
            samples - 1)) {
        ++s_rspOscBulkRejected;
        rsp_lane_reject(RspLaneReject::StateBoundary, samples - 1);
        return true;
    }

    lane.samples = (uint8_t)samples;
    ++s_rspOscBulkRuns;
    s_rspOscBulkSamples += samples - 1;
    return true;
}

// Collapse a custom instrument's two nested SFX clocks into one descriptor.
// The first scalar sample has already selected the outer custom note, resolved
// the nested SFX note and performed harsh-change detection. From that point a
// run is steady iff both clocks remain in their current no-effect notes. The
// endpoint checks are completed for both clocks before either is committed,
// so rejection cannot leave partially advanced authoritative state.
// This is chunk-level control code, not part of the sample-major working set.
// Leaving its ~1 KiB body in Audio.o's normal function sequence put it
// immediately before FillAudioBufferFixed and recolored that 9 KiB loop in the
// VR4300's direct-mapped I-cache. The cold section is a placement decision,
// not a frequency claim: one call per custom channel/chunk can afford an I$
// miss; every channel-sample in the fill loop cannot.
__attribute__((noinline, section(".fake08_cold")))
bool Audio::plan_custom_steady_lane(
    int channel, size_t samples, fixed16_t music_offset_step,
    bool music_gain_changes, fixed16_t music_master_gain,
    fixed16_t sfx_master_gain, N64AudioRspOscillatorLane& lane,
    bool& rsp_eligible)
{
    rsp_eligible = false;
    if (samples <= 1)
        return false;

    sfxChannel_fixed &channelState =
        _audioStateFixed._sfxChannels[channel];
    z8::fixed_synth_param &synth = channelState.last_synth;
    sfx_state_fixed &main = channelState.main_sfx;
    sfx_state_fixed &custom = channelState.custom_sfx;
    sfx_note_cache const &mainMemo = main.note_cache;
    sfx_note_cache const &customMemo = custom.note_cache;

#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    if (channelState.fade > 0 || main.sfx < 0 || custom.sfx < 0)
        ++s_customSpanReject[0];
    else if (!mainMemo.valid || !customMemo.valid
             || mainMemo.note_id != fixed16_to_int(main.offset)
             || customMemo.note_id != fixed16_to_int(custom.offset))
        ++s_customSpanReject[1];
    else if (mainMemo.fx != FX_NO_EFFECT
             || customMemo.fx != FX_NO_EFFECT) {
        ++s_customSpanReject[2];
        ++s_customOuterFx[(uint8_t)mainMemo.fx & 7u];
        ++s_customNestedFx[(uint8_t)customMemo.fx & 7u];
        ++s_customFxInstrument[customMemo.instrument & 7u];
    }
    else if (!mainMemo.custom || customMemo.custom
             || mainMemo.base_volume <= 0 || customMemo.base_volume <= 0
             || filter_detune(synth.filters) != 0
             || synth.instrument >= z8::synth::INST_NOISE) {
        ++s_customSpanReject[3];
        s_customShapeReject[0] += !mainMemo.custom;
        s_customShapeReject[1] += customMemo.custom;
        s_customShapeReject[2] += mainMemo.base_volume <= 0;
        s_customShapeReject[3] += customMemo.base_volume <= 0;
        s_customShapeReject[4] += filter_detune(synth.filters) != 0;
        s_customShapeReject[5] +=
            synth.instrument >= z8::synth::INST_NOISE;
        ++s_customShapeInstrument[customMemo.instrument & 7u];
    }
#endif

    if (channelState.fade > 0 || main.sfx < 0 || custom.sfx < 0
        || !mainMemo.valid || !customMemo.valid
        || mainMemo.note_id != fixed16_to_int(main.offset)
        || customMemo.note_id != fixed16_to_int(custom.offset)
        || mainMemo.fx != FX_NO_EFFECT || customMemo.fx != FX_NO_EFFECT
        || !mainMemo.custom || customMemo.custom
        || mainMemo.base_volume <= 0 || customMemo.base_volume <= 0
        || filter_detune(synth.filters) != 0
        || synth.instrument >= z8::synth::INST_NOISE)
        return false;

    // A music fade can stop and relaunch every music channel even though a
    // nested custom synth currently carries is_music=false. Treat that global
    // state transition as a boundary, not merely as a gain ramp.
    if (channelState.is_music && music_gain_changes) {
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        ++s_customSpanReject[4];
#endif
        return false;
    }

    if (channelState.is_music
        && _audioStateFixed._musicChannel.pattern >= 0
        && (fixed16_t)(
            (uint32_t)_audioStateFixed._musicChannel.offset
            + (uint32_t)music_offset_step * (uint32_t)(samples - 1))
            >= _audioStateFixed._musicChannel.length) {
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        ++s_customSpanReject[4];
#endif
        return false;
    }

    // Keep the existing runtime A/B control authoritative. In the disabled
    // arm both the ordinary and nested sequencers must remain sample-owned so
    // the probe still measures the same architectural boundary.
    if (g_n64AudioRspBulkAdvance != 1
        || g_n64AudioRspCustomSpan != 1)
        return false;

    uint32_t const count = (uint32_t)(samples - 1);
    auto const endpoint = [count](
        sfx_state_fixed const &state, sfx_note_cache const &memo,
        bool canLoop, fixed16_t &nextOffset, fixed16_t &nextTime) {
        nextOffset = (fixed16_t)(
            (uint32_t)state.offset
            + (uint32_t)memo.offset_per_frame * count);
        nextTime = (fixed16_t)(
            (uint32_t)state.time
            + (uint32_t)memo.offset_per_frame * count);
        return fixed16_to_int(nextOffset) == memo.note_id
            && !(canLoop && memo.loop_range > 0
                 && nextOffset >= memo.loop_end)
            && !(memo.has_end && nextTime >= memo.end_time);
    };

    fixed16_t mainOffset, mainTime, customOffset, customTime;
    if (!endpoint(main, mainMemo, channelState.can_loop,
                  mainOffset, mainTime)
        || !endpoint(custom, customMemo, true,
                     customOffset, customTime)) {
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
        ++s_customSpanReject[5];
#endif
        return false;
    }

    lane.phi = synth.phi;
    lane.dphi = customMemo.phi_step;
    lane.gain = fixed16_mul(
        synth.volume,
        synth.is_music ? music_master_gain : sfx_master_gain);
    lane.instrument = synth.instrument;
    lane.filters = synth.filters;
    lane.samples = (uint8_t)samples;
    rsp_eligible = rsp_osc_kernel_supported_zero_detune(
        lane.instrument, lane.filters);

    // Buzzed saw uses one extra unwrapped phase bit. The CPU span renderer
    // carries it exactly, while the current RSP command only carries the
    // starting cycle, so retain the state bulk advance but route a crossing
    // chunk through the CPU backend.
    if (rsp_eligible && lane.instrument == z8::synth::INST_SAW
        && (lane.filters & 0x4) != 0) {
        uint32_t phi = (uint32_t)lane.phi;
        uint32_t const startPhi = phi;
        uint32_t const step = (uint32_t)lane.dphi;
        for (size_t sample = 1; sample < samples; ++sample) {
            phi += step;
            if (((phi ^ startPhi) & (uint32_t)FIXED16_ONE) != 0) {
                rsp_lane_reject(
                    RspLaneReject::BuzzBoundary, samples - 1);
                rsp_eligible = false;
                break;
            }
        }
    }

    main.offset = mainOffset;
    main.time = mainTime;
    custom.offset = customOffset;
    custom.time = customTime;
    synth.phi = (fixed16_t)(
        (uint32_t)synth.phi
        + (uint32_t)customMemo.phi_step * count);

    ++s_rspOscBulkRuns;
    s_rspOscBulkSamples += count;
    ++s_customSteadyLanes;
    s_customSteadySamples += samples;
#if defined(FAKE08_AUDIO_DETAIL_PROBE)
    ++s_customSteadyInstrument[lane.instrument];
#endif
    return true;
}

// Effect-driven custom instruments cannot use one constant dphi/gain pair,
// but their two sequencers can still run once per chunk instead of re-entering
// the sample-major front half. This first exact form deliberately admits only
// effects whose outer note keeps a constant pitch; that keeps the nested memo
// identity stable while covering Lowmemsky's dominant slide/fade material.
// The CPU authors frac(phi) and gain in channel order, the RSP performs the
// expensive waveform and scatters directly into its live mix plane.
__attribute__((noinline, section(".fake08_cold")))
bool Audio::plan_custom_effect_lane(
    int channel, size_t samples, fixed16_t music_offset_step,
    bool music_gain_changes, fixed16_t music_master_gain,
    fixed16_t sfx_master_gain, N64AudioRspOscillatorLane& lane,
    N64AudioRspOscillatorVariableLane& variable, bool& rsp_eligible)
{
    rsp_eligible = false;
    if (samples <= 1 || samples > 32
        || g_n64AudioRspBulkAdvance != 1
        || g_n64AudioRspCustomSpan != 1
        || g_n64AudioRspVariableSpan != 1)
        return false;

    sfxChannel_fixed &channelState =
        _audioStateFixed._sfxChannels[channel];
    sfx_state_fixed const &main = channelState.main_sfx;
    sfx_state_fixed const &custom = channelState.custom_sfx;
    sfx_note_cache const &mainMemo = main.note_cache;
    sfx_note_cache const &customMemo = custom.note_cache;
    z8::fixed_synth_param const &synth = channelState.last_synth;

    auto const outerFxSupported = [](int fx) {
        return fx == FX_NO_EFFECT || fx == FX_FADE_IN
            || fx == FX_FADE_OUT;
    };
    auto const nestedFxSupported = [](int fx) {
        return fx == FX_NO_EFFECT || fx == FX_SLIDE
            || fx == FX_FADE_IN || fx == FX_FADE_OUT;
    };
    if (channelState.fade > 0 || main.sfx < 0 || custom.sfx < 0
        || !mainMemo.valid || !customMemo.valid
        || mainMemo.note_id != fixed16_to_int(main.offset)
        || customMemo.note_id != fixed16_to_int(custom.offset)
        || !mainMemo.custom || customMemo.custom
        || mainMemo.base_volume <= 0 || customMemo.base_volume <= 0
        || (mainMemo.fx == FX_NO_EFFECT
            && customMemo.fx == FX_NO_EFFECT)
        || !outerFxSupported(mainMemo.fx)
        || !nestedFxSupported(customMemo.fx)
        || filter_detune(synth.filters) != 0
        || synth.instrument >= z8::synth::INST_NOISE
        || (synth.instrument == z8::synth::INST_SAW
            && (synth.filters & 0x4) != 0)
        || (channelState.is_music && music_gain_changes))
        return false;

    if (channelState.is_music
        && _audioStateFixed._musicChannel.pattern >= 0
        && (fixed16_t)(
            (uint32_t)_audioStateFixed._musicChannel.offset
            + (uint32_t)music_offset_step * (uint32_t)(samples - 1))
            >= _audioStateFixed._musicChannel.length)
        return false;

    uint32_t const count = (uint32_t)(samples - 1);
    auto const endpoint = [count](
        sfx_state_fixed const &state, sfx_note_cache const &memo,
        bool canLoop, fixed16_t &nextOffset, fixed16_t &nextTime) {
        nextOffset = (fixed16_t)(
            (uint32_t)state.offset
            + (uint32_t)memo.offset_per_frame * count);
        nextTime = (fixed16_t)(
            (uint32_t)state.time
            + (uint32_t)memo.offset_per_frame * count);
        return fixed16_to_int(nextOffset) == memo.note_id
            && !(canLoop && memo.loop_range > 0
                 && nextOffset >= memo.loop_end)
            && !(memo.has_end && nextTime >= memo.end_time);
    };
    fixed16_t mainOffset, mainTime, customOffset, customTime;
    if (!endpoint(main, mainMemo, channelState.can_loop,
                  mainOffset, mainTime)
        || !endpoint(custom, customMemo, true,
                     customOffset, customTime))
        return false;

    rsp_eligible = rsp_osc_kernel_supported_zero_detune(
        synth.instrument, synth.filters);
    if (!rsp_eligible)
        return false;

    fixed16_t const firstGain = fixed16_mul(
        synth.volume,
        synth.is_music ? music_master_gain : sfx_master_gain);
    // The compact table carries the low half. Zero and 1.0 have the same low
    // half, so keep exactly-1.0 and any out-of-domain gain on the scalar path.
    if (firstGain < 0 || firstGain >= FIXED16_ONE)
        return false;

    z8::fixed_synth_param synthTrial = synth;
    variable.phase[0] = (uint16_t)synth.phi;
    variable.gain[0] = (uint16_t)firstGain;

    bool const halfRate =
        (_memory->hwState.half_rate & (1 << (channel + 4))) != 0;
    int32_t const rateDenom =
        (_memory->hwState.half_rate & (1 << channel)) ? 44100 : 22050;
    fixed16_t const freqBase = key_to_freq_fixed(24);
    fixed16_t mainFreq = mainMemo.fx == FX_NO_EFFECT
        ? mainMemo.freq : mainMemo.base_freq;
    if (mainMemo.fx != FX_NO_EFFECT && halfRate)
        mainFreq = fixed16_mul(mainFreq, fixed16_from_float(0.5f));
    fixed16_t const freqFactor = fixed16_div(mainFreq, freqBase);

    // Sample zero has already resolved the nested memo with this outer pitch.
    // The admitted outer effects change volume only, so its identity remains
    // invariant for the rest of the chunk. Refuse the span rather than paying
    // validate/rebuild work in every table entry if that invariant is ever
    // broken by a new caller or effect.
    if (customMemo.sfx != custom.sfx
        || customMemo.freq_factor != freqFactor
        || customMemo.length != 0
        || customMemo.rate_denom != rateDenom
        || customMemo.half_rate != halfRate
        || customMemo.is_music)
        return false;

    fixed16_t mainCursor = main.offset;
    fixed16_t mainClock = main.time;
    fixed16_t customCursor = custom.offset;
    fixed16_t customClock = custom.time;
    fixed16_t const nestedSlideStart =
        customMemo.fx == FX_SLIDE
            ? key_to_freq_fixed(custom.prev_key) : 0;

#if defined(FAKE08_AUDIO_RSP_VARIABLE_ORACLE)
    // The old generic double-sequencer remains the optional semantic oracle.
    // The shipping path below is intentionally specialized, but every
    // phase/gain entry and committed clock is checked against the exact code
    // it replaces before the RSP is allowed to consume the table.
    sfx_state_fixed mainOracle = main;
    sfx_state_fixed customOracle = custom;
    z8::fixed_synth_param synthOracle = synth;
#endif

    for (size_t sample = 1; sample < samples; ++sample) {
        fixed16_t mainVolume = mainMemo.base_volume;
        if (mainMemo.fx == FX_FADE_IN)
            mainVolume = fixed16_mul(
                mainVolume, fixed16_frac(mainCursor));
        else if (mainMemo.fx == FX_FADE_OUT)
            mainVolume = fixed16_mul(
                mainVolume, FIXED16_ONE - fixed16_frac(mainCursor));
        if (mainVolume <= 0)
            return false;

        fixed16_t nestedVolume = customMemo.base_volume;
        fixed16_t nestedFreq = customMemo.base_freq;
        fixed16_t const nestedT = fixed16_frac(customCursor);
        if (customMemo.fx == FX_SLIDE) {
            nestedFreq = fixed16_lerp(
                nestedSlideStart, nestedFreq, nestedT);
            if (custom.prev_vol > 0)
                nestedVolume = fixed16_lerp(
                    custom.prev_vol, nestedVolume, nestedT);
        } else if (customMemo.fx == FX_FADE_IN) {
            nestedVolume = fixed16_mul(nestedVolume, nestedT);
        } else if (customMemo.fx == FX_FADE_OUT) {
            nestedVolume = fixed16_mul(
                nestedVolume, FIXED16_ONE - nestedT);
        }
        if (customMemo.fx != FX_NO_EFFECT && halfRate)
            nestedFreq = fixed16_mul(
                nestedFreq, fixed16_from_float(0.5f));
        else if (customMemo.fx == FX_NO_EFFECT)
            nestedFreq = customMemo.freq;

        z8::fixed_synth_param next = synthTrial;
        next.key = customMemo.key;
        next.freq = nestedFreq;
        next.instrument = customMemo.instrument;
        next.custom = customMemo.custom;
        next.filters = customMemo.filters;
        next.volume = fixed16_mul(nestedVolume, mainVolume);
        next.is_music = customMemo.is_music;
        fixed16_t const phiStep = customMemo.fx == FX_NO_EFFECT
            ? customMemo.phi_step
            : audio_div_positive(nestedFreq, (uint32_t)rateDenom);
        next.phi = (fixed16_t)(
            (uint32_t)synthTrial.phi + (uint32_t)phiStep);

        mainCursor = (fixed16_t)(
            (uint32_t)mainCursor + (uint32_t)mainMemo.offset_per_frame);
        mainClock = (fixed16_t)(
            (uint32_t)mainClock + (uint32_t)mainMemo.offset_per_frame);
        customCursor = (fixed16_t)(
            (uint32_t)customCursor
            + (uint32_t)customMemo.offset_per_frame);
        customClock = (fixed16_t)(
            (uint32_t)customClock
            + (uint32_t)customMemo.offset_per_frame);

        bool const volumeChanged =
            fixed16_abs(next.volume - synthTrial.volume)
                > fixed16_from_float(0.1f);
        bool const instrumentChanged =
            next.instrument != synthTrial.instrument;
        bool frequencyChanged = false;
        if (!volumeChanged && !instrumentChanged
            && next.freq != synthTrial.freq) {
            fixed16_t const threshold = fixed16_mul(
                std::min(next.freq, synthTrial.freq),
                fixed16_from_float(0.01f));
            frequencyChanged =
                fixed16_abs(next.freq - synthTrial.freq) > threshold;
        }
        if (volumeChanged || instrumentChanged || frequencyChanged
            || next.instrument != synth.instrument
            || next.filters != synth.filters)
            return false;

        fixed16_t const gain = fixed16_mul(
            next.volume,
            next.is_music ? music_master_gain : sfx_master_gain);
        if (gain < 0 || gain >= FIXED16_ONE)
            return false;
        variable.phase[sample] = (uint16_t)next.phi;
        variable.gain[sample] = (uint16_t)gain;

#if defined(FAKE08_AUDIO_RSP_VARIABLE_ORACLE)
        z8::fixed_synth_param oracleNext;
        oracleNext.phi = synthOracle.phi;
        oracleNext.last_advance = synthOracle.last_advance;
        oracleNext.last_sample = synthOracle.last_sample;
        oracleNext.noise_phi_delta = synthOracle.noise_phi_delta;
        oracleNext.noise_scale = synthOracle.noise_scale;
        oracleNext.noise_gain_key = synthOracle.noise_gain_key;
        oracleNext.noise_gain_term = synthOracle.noise_gain_term;
        fixed16_t const oracleMainBaseOffset = mainOracle.offset;
        update_sfx_state_fixed(
            mainOracle, oracleNext, FIXED16_ONE, channelState.length,
            channelState.is_music, channelState.can_loop,
            halfRate, rateDenom);
        fixed16_t const oracleMainVolume = oracleNext.volume;
        oracleNext.phi = synthOracle.phi;
        fixed16_t const oracleFreqFactor =
            fixed16_div(oracleNext.freq, freqBase);
        validate_note_cache_identity(
            customOracle, oracleFreqFactor, 0, false,
            halfRate, rateDenom);
        update_sfx_state_fixed(
            customOracle, oracleNext, oracleFreqFactor, 0, false, true,
            halfRate, rateDenom);
        oracleNext.volume = fixed16_mul(
            oracleNext.volume, oracleMainVolume);
        fixed16_t const oracleGain = fixed16_mul(
            oracleNext.volume,
            oracleNext.is_music ? music_master_gain : sfx_master_gain);
        assertf(
            mainOracle.offset >= oracleMainBaseOffset
            && mainOracle.offset == mainCursor
            && mainOracle.time == mainClock
            && customOracle.offset == customCursor
            && customOracle.time == customClock
            && oracleFreqFactor == freqFactor
            && oracleNext.key == next.key
            && oracleNext.freq == next.freq
            && oracleNext.instrument == next.instrument
            && oracleNext.custom == next.custom
            && oracleNext.filters == next.filters
            && oracleNext.volume == next.volume
            && oracleNext.phi == next.phi
            && oracleNext.is_music == next.is_music
            && oracleGain == gain,
            "custom variable direct oracle mismatch ch=%d sample=%u",
            channel, (unsigned)sample);
        synthOracle = oracleNext;
#endif
        synthTrial = next;
    }
    for (size_t sample = samples; sample < 32; ++sample) {
        variable.phase[sample] = 0;
        variable.gain[sample] = 0;
    }

    assert(mainCursor == mainOffset && mainClock == mainTime);
    assert(customCursor == customOffset && customClock == customTime);
    channelState.main_sfx.offset = mainOffset;
    channelState.main_sfx.time = mainTime;
    channelState.custom_sfx.offset = customOffset;
    channelState.custom_sfx.time = customTime;
    channelState.last_synth = synthTrial;

    lane.phi = synth.phi;
    lane.dphi = 0;
    lane.gain = 0;
    lane.instrument = synth.instrument;
    lane.filters = synth.filters;
    lane.samples = (uint8_t)samples;
    lane.reserved = 1;
    ++s_rspOscBulkRuns;
    s_rspOscBulkSamples += count;
    ++s_customVariableLanes;
    s_customVariableSamples += samples;
    return true;
}
#endif


void Audio::FillMonoAudioBuffer(void *audioBuffer, size_t offset, size_t size){
    if (audioBuffer == nullptr) {
        return;
    }

    int16_t *buffer = (int16_t *)audioBuffer;

    // Output silence when paused
    if (_paused) {
        for (size_t i = 0; i < size; ++i){
            buffer[i] = 0;
        }
        return;
    }

    for (size_t i = 0; i < size; ++i){
        float channel_mix = 0.0f;

        bool is_pause = _memory->drawState.soundPauseState == 1;

        for (int chan = 0; chan < 4; ++chan) {
            double inv_frames_per_second = ((_memory->hwState.half_rate & (1 << chan)) ? 0.5 : 1.0) / 22050.0;

            sfxChannel& channel_state = _audioState._sfxChannels[chan];

            // Advance music using the first channel
            if (chan == 0 && _audioState._musicChannel.pattern != -1 && !is_pause)
            {
                double const offset_per_second = 22050.0 / 183.0;
                double const offset_per_frame = offset_per_second * inv_frames_per_second;
                _audioState._musicChannel.offset += offset_per_frame;
                _audioState._musicChannel.fade_volume += (float)(_audioState._musicChannel.fade_volume_step * inv_frames_per_second);
                _audioState._musicChannel.fade_volume = clamp(_audioState._musicChannel.fade_volume, 0.f, 1.f);

                if (_audioState._musicChannel.fade_volume_step < 0 && _audioState._musicChannel.fade_volume <= 0)
                {
                    set_music_pattern(-1);
                }
                else if (_audioState._musicChannel.offset >= _audioState._musicChannel.length)
                {
                    int16_t next_pattern = _audioState._musicChannel.pattern + 1;
                    int16_t next_count = _audioState._musicChannel.count + 1;
                    if (_memory->songs[_audioState._musicChannel.pattern].getStop())
                    {
                        next_pattern = -1;
                        next_count = -1;
                    }
                    else if (_memory->songs[_audioState._musicChannel.pattern].getLoop())
                        while (--next_pattern > 0 && !_memory->songs[next_pattern].getStart())
                            ;

                    _audioState._musicChannel.count = next_count;
                    set_music_pattern(next_pattern);
                }
            }

            // if no sfx is playing and there is a music sfx stored
            if (channel_state.main_sfx.sfx == -1 && channel_state.sfx_music != -1 && !is_pause)
            {
                int const index = channel_state.sfx_music;
                assert(index >= 0 && index < 64);
                struct sfx const& sfx_data = _memory->sfx[index];

                bool want_play = true;
                int const speed = std::max(1, (int)sfx_data.speed);
                double new_offset = _audioState._musicChannel.offset / speed;

                float const loop_range = (float)(sfx_data.loopRangeEnd - sfx_data.loopRangeStart);
                if (loop_range > 0.f && channel_state.can_loop)
                {
                    if (new_offset > sfx_data.loopRangeStart)
                        new_offset = std::fmod(new_offset - sfx_data.loopRangeStart, loop_range) + sfx_data.loopRangeStart;
                }
                else
                {
                    if (new_offset > 32.0)
                        want_play = false;
                }

                if (want_play)
                {
                    launch_sfx(index, chan, (float)new_offset, 0, true);
                }
                channel_state.sfx_music = -1;
            }

            z8::synth_param& last_synth = channel_state.last_synth;
            z8::synth_param new_synth;
            new_synth.phi = last_synth.phi;
            new_synth.last_advance = last_synth.last_advance;
            new_synth.last_sample = last_synth.last_sample;
            float value = 0.0f;

            if (!is_pause)
            {
                double main_sfx_base_offset = channel_state.main_sfx.offset;
                bool half_rate = _memory->hwState.half_rate & (1 << (chan + 4));
                update_sfx_state(channel_state.main_sfx, new_synth, 1.0f, channel_state.length, 
                                channel_state.is_music, channel_state.can_loop, half_rate, inv_frames_per_second);

                bool restart_custom = new_synth.instrument != channel_state.last_main_instrument || 
                                      new_synth.key != channel_state.last_main_key;
                channel_state.last_main_instrument = new_synth.instrument;
                channel_state.last_main_key = new_synth.key;

                if (new_synth.volume > 0.0f)
                {
                    if (new_synth.custom)
                    {
                        if (channel_state.main_sfx.offset < main_sfx_base_offset) restart_custom = true;
                        if (channel_state.custom_sfx.sfx == -1 && 
                            std::floor(main_sfx_base_offset) != std::floor(channel_state.main_sfx.offset)) 
                            restart_custom = true;

                        if (restart_custom)
                        {
                            channel_state.custom_sfx.sfx = new_synth.instrument;
                            channel_state.custom_sfx.offset = 0.0;
                            channel_state.custom_sfx.time = 0.0;
                        }
                        new_synth.phi = last_synth.phi;
                        float const freq_base = key_to_freq(24);
                        float freq_factor = new_synth.freq / freq_base;
                        float main_sfx_volume = new_synth.volume;
                        update_sfx_state(channel_state.custom_sfx, new_synth, freq_factor, 0.0f, false, true, half_rate, inv_frames_per_second);
                        new_synth.volume *= main_sfx_volume;
                    }
                    value = get_synth_sample(new_synth);
                }
            }

            float freq_threshold = std::min(new_synth.freq, last_synth.freq) * 0.01f;
            if (std::abs(new_synth.volume - last_synth.volume) > 0.1f
                || std::abs(new_synth.freq - last_synth.freq) > freq_threshold
                || new_synth.instrument != last_synth.instrument)
            {
                if (channel_state.fade <= 0.0f)
                {
                    channel_state.fade_synth = last_synth;
                }
                channel_state.fade = 1.0f;
                new_synth.phi = std::fmod(new_synth.phi, 1.0f);
            }
            last_synth = new_synth;

            uint8_t reverb = (last_synth.filters / 24) % 3;
            uint8_t dampen = (last_synth.filters / 72) % 3;
            float chan_reverb1_value = reverb == 1 ? 1.0f : 0.0f;
            float chan_reverb2_value = reverb == 2 ? 1.0f : 0.0f;
            float chan_damp1_value = dampen == 1 ? 1.0f : 0.0f;
            float chan_damp2_value = dampen == 2 ? 1.0f : 0.0f;

            if (channel_state.fade > 0.0f)
            {
                channel_state.fade_synth.phi = channel_state.fade_synth.phi + 
                    (float)(channel_state.fade_synth.freq * inv_frames_per_second);
                float value_fade = get_synth_sample(channel_state.fade_synth);
                
                value = lerp(value, value_fade, channel_state.fade);

                uint8_t fade_reverb = (channel_state.fade_synth.filters / 24) % 3;
                uint8_t fade_dampen = (channel_state.fade_synth.filters / 72) % 3;
                chan_reverb1_value = lerp(chan_reverb1_value, fade_reverb == 1 ? 1.0f : 0.0f, channel_state.fade);
                chan_reverb2_value = lerp(chan_reverb2_value, fade_reverb == 2 ? 1.0f : 0.0f, channel_state.fade);
                chan_damp1_value = lerp(chan_damp1_value, fade_dampen == 1 ? 1.0f : 0.0f, channel_state.fade);
                chan_damp2_value = lerp(chan_damp2_value, fade_dampen == 2 ? 1.0f : 0.0f, channel_state.fade);

                channel_state.fade -= (float)(130.0 * inv_frames_per_second);
            }

            if (_memory->hwState.reverb & (1 << (chan + 4))) chan_reverb1_value = 1.0f;
            if (_memory->hwState.reverb & (1 << chan)) chan_reverb2_value = 1.0f;
            if (_memory->hwState.lowpass & (1 << (chan + 4))) chan_damp1_value = 1.0f;
            if (_memory->hwState.lowpass & (1 << chan)) chan_damp2_value = 1.0f;
            
            if (chan_reverb1_value > 0.0f) 
                value += chan_reverb1_value * channel_state.reverb_2[channel_state.reverb_index % 366] * 0.5f;
            if (chan_reverb2_value > 0.0f) 
                value += chan_reverb2_value * channel_state.reverb_4[channel_state.reverb_index % 732] * 0.5f;

            channel_state.reverb_2[channel_state.reverb_index % 366] = value;
            channel_state.reverb_4[channel_state.reverb_index % 732] = value;
            ++channel_state.reverb_index;

            float value_damp1 = channel_state.damp1.run(value);
            if (chan_damp1_value > 0.0f) value = lerp(value, value_damp1, chan_damp1_value);

            float value_damp2 = channel_state.damp2.run(value);
            if (chan_damp2_value > 0.0f) value = lerp(value, value_damp2, chan_damp2_value);

            int16_t chan_sample = (int16_t)(32767.99f * std::clamp(value, -0.99f, 0.99f));

            // Both variants are pure bitmasks in real PICO-8 -- they clear
            // low precision bits and leave the sample where it is. They do NOT
            // rescale the quantized value back toward full scale, which is
            // what this code used to do (/0x1000 * 0x1249); that made the
            // effect louder as well as crunchier, and in the second variant it
            // overflowed int16 and flipped sign on loud bass.
            //
            // Verified against PICO-8 0.2.7 by recording its own audio output
            // (extcmd("audio_rec")) from a full-volume sawtooth and reading the
            // sample values back: variant A produced exactly {0, +-4096, +-8192}
            // and variant B produced values of the form (top nibble | 0..7).
            // The old formula would have produced multiples of 4681, which
            // appear nowhere in the recordings -- nor does the constant 0x1249
            // appear anywhere in the PICO-8 binary.
            if (_memory->hwState.distort & (1 << chan))
            {
                // Sign-magnitude: masks the magnitude, so the result can never
                // grow. A plain AND would round away from zero for negatives
                // and can *increase* magnitude -- the recording rules that out,
                // since this variant never reached the -12288 that the plain-AND
                // variant below does on the same input.
                int32_t mag = chan_sample < 0 ? -(int32_t)chan_sample : (int32_t)chan_sample;
                mag &= 0xf000;
                chan_sample = (int16_t)(chan_sample < 0 ? -mag : mag);
            }
            else if (_memory->hwState.distort & (1 << (chan + 4)))
            {
                // Plain AND, deliberately not sign-aware -- that asymmetry is
                // the difference between the two variants.
                chan_sample = (int16_t)(chan_sample & 0xf007);
            }
            channel_mix += chan_sample;
        }

        buffer[i] = (int16_t)std::clamp(channel_mix, -32767.9f, 32767.9f);
    }
}

#if defined(__N64__) && !defined(FAKE08_AUDIO_DETAIL_PROBE)
// Cache-color the code linked after Audio.o. The VR4300 has a 16KB
// direct-mapped I-cache, and this fill calls synth::waveform_fixed from a loop
// whose own body is several kilobytes. A fixed-window ares sweep of the saved
// ld45 replay selected the waveform phase originally reached with 10752 bytes:
// versus the old 888-byte phase it reduced modeled fill cycles by 18.7% and I$
// misses by 85.3%. The shipping reservation is now 9760 bytes to retain that
// same phase after the arpeggio spacer, compact state helper, and cold phaser
// split. The complementary tail in
// synth.cpp keeps later text and data at a constant cache phase while this
// front reservation moves the oscillator. It runs only once during RSP
// initialization; its purpose is the link placement of the hot function that
// follows it.
extern "C" __attribute__((noinline, used))
void n64_audio_icache_color_pad() {
#ifndef FAKE08_AUDIO_ICACHE_PAD
#if defined(FAKE08_AUDIO_OSC_KERNEL)
// Square admission adds one 32-byte link-alignment quantum to the established
// oscillator-kernel fill. Take that quantum out of the front reservation so
// synth::waveform_fixed keeps the replay-swept address. synth.cpp removes the
// same quantum from the complete window, preserving every later address too.
#define FAKE08_AUDIO_ICACHE_PAD 9600
#else
#define FAKE08_AUDIO_ICACHE_PAD 9760
#endif
#endif
#define FAKE08_AUDIO_PAD_STRING_INNER(x) #x
#define FAKE08_AUDIO_PAD_STRING(x) FAKE08_AUDIO_PAD_STRING_INNER(x)
    __asm__ volatile(
        ".space " FAKE08_AUDIO_PAD_STRING(FAKE08_AUDIO_ICACHE_PAD) "\n");
}
#undef FAKE08_AUDIO_PAD_STRING
#undef FAKE08_AUDIO_PAD_STRING_INNER
#endif
