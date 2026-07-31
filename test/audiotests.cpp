#include "doctest.h"
#include "../source/Audio.h"
#include "../source/PicoRam.h"
#include "../source/cart.h"
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

typedef struct WAV_HEADER {
  /* RIFF Chunk Descriptor */
  uint8_t RIFF[4] = {'R', 'I', 'F', 'F'}; // RIFF Header Magic header
  uint32_t ChunkSize;                     // RIFF Chunk Size
  uint8_t WAVE[4] = {'W', 'A', 'V', 'E'}; // WAVE Header
  /* "fmt" sub-chunk */
  uint8_t fmt[4] = {'f', 'm', 't', ' '}; // FMT header
  uint32_t Subchunk1Size = 16;           // Size of the fmt chunk
  uint16_t AudioFormat = 1; // Audio format 1=PCM,6=mulaw,7=alaw,     257=IBM
                            // Mu-Law, 258=IBM A-Law, 259=ADPCM
  uint16_t NumOfChan = 1;   // Number of channels 1=Mono 2=Sterio
  uint32_t SamplesPerSec = 22050;   // Sampling Frequency in Hz
  uint32_t bytesPerSec = 22050 * 2; // bytes per second
  uint16_t blockAlign = 2;          // 2=16-bit mono, 4=16-bit stereo
  uint16_t bitsPerSample = 16;      // Number of bits per sample
  /* "data" sub-chunk */
  uint8_t Subchunk2ID[4] = {'d', 'a', 't', 'a'}; // "data"  string
  uint32_t Subchunk2Size;                        // Sampled data length
} wav_hdr;

void write_wav(std::istream *in, const char *output_filename) {
  static_assert(sizeof(wav_hdr) == 44, "");

  std::string in_name = "test.bin"; // raw pcm data without wave header

  uint32_t fsize = in->tellg();
  in->seekg(0, std::ios::end);
  fsize = (uint32_t)in->tellg() - fsize;
  in->seekg(0, std::ios::beg);

  wav_hdr wav;
  wav.ChunkSize = fsize + sizeof(wav_hdr) - 8;
  wav.Subchunk2Size = fsize + sizeof(wav_hdr) - 44;

  std::ofstream out(output_filename, std::ios::binary);
  out.write(reinterpret_cast<const char *>(&wav), sizeof(wav));

  int16_t d;
  for (int i = 0; i < fsize; ++i) {
    // TODO: read/write in blocks
    in->read(reinterpret_cast<char *>(&d), sizeof(int16_t));
    out.write(reinterpret_cast<char *>(&d), sizeof(int16_t));
  }
}

TEST_CASE("vibrato produces triangle wave modulation") {
    PicoRam picoRam;
    picoRam.Reset();
    Audio* audio = new Audio(&picoRam);

    // Set up SFX 0: single note with vibrato effect, square wave for easy analysis
    // Pitch 24 (C-2), waveform 3 (square), volume 7, effect 2 (vibrato)
    for (int n = 0; n < 32; n++) {
        picoRam.sfx[0].notes[n].setKey(24);
        picoRam.sfx[0].notes[n].setWaveform(3);
        picoRam.sfx[0].notes[n].setVolume(7);
        picoRam.sfx[0].notes[n].setEffect(FX_VIBRATO);
    }
    picoRam.sfx[0].speed = 16;

    audio->api_sfx(0, 0, 0, 31);

    // Generate 1 second of audio (22050 samples)
    const int num_samples = 22050;
    int16_t samples[num_samples];
    audio->FillMonoAudioBuffer(samples, 0, num_samples);

    // Measure zero-crossing intervals to detect pitch modulation shape.
    // Vibrato modulates the pitch, so zero-crossing intervals vary over
    // time. With correct triangle modulation, intervals change smoothly.
    // With the sawtooth bug, intervals jump abruptly at cycle boundaries.
    //
    // Collect zero-crossing intervals and check that consecutive intervals
    // never jump by more than a threshold (smooth modulation).
    std::vector<int> zc_intervals;
    int last_zc = -1;
    for (int i = 1; i < num_samples; i++) {
        if ((samples[i-1] <= 0 && samples[i] > 0)) {
            if (last_zc >= 0) {
                zc_intervals.push_back(i - last_zc);
            }
            last_zc = i;
        }
    }

    // With vibrato at C-2 (~261 Hz), we expect ~261 zero crossings/sec,
    // so ~261 intervals in 1 second. Check we got a reasonable number.
    CHECK(zc_intervals.size() > 100);

    // Find the maximum jump between consecutive zero-crossing intervals.
    // Triangle modulation: intervals change by ~1 sample between crossings.
    // Sawtooth bug: intervals jump by several samples at the discontinuity.
    int max_interval_jump = 0;
    for (size_t i = 1; i < zc_intervals.size(); i++) {
        int jump = std::abs(zc_intervals[i] - zc_intervals[i-1]);
        if (jump > max_interval_jump) max_interval_jump = jump;
    }

    // With triangle vibrato, max jump should be small (<=4 samples).
    // With sawtooth bug, jumps of 8+ samples occur at cycle boundaries.
    CHECK(max_interval_jump <= 5);

    // Also verify the signal is non-silent (vibrato didn't kill the output)
    float rms = 0;
    for (int i = 0; i < num_samples; i++) {
        rms += (float)samples[i] * samples[i];
    }
    rms = std::sqrt(rms / num_samples);
    CHECK(rms > 100.0f);

    delete audio;
}

TEST_CASE("audio class behaves as expected") {
    //general setup
    PicoRam picoRam;
    picoRam.Reset();
    Audio* audio = new Audio(&picoRam);
    audioState_t* audioState = audio->getAudioState();

    // Note: The custom instrument tests have been removed as the new audio
    // implementation no longer exposes getSampleForSfx as a public method
    // and the internal structure has changed significantly.

    SUBCASE("Audio constructor sets sfx channels to -1") {
        bool allChannelsOff = true;
        
        for(int i = 0; i < 4; i++) {
            allChannelsOff &= audioState->_sfxChannels[i].main_sfx.sfx == -1;
        }

        CHECK(allChannelsOff);
    }
    SUBCASE("api_sfx() with valid values sets the sfx to be played") {
        int channel = 0;
        int sfxId = 3;
        audio->api_sfx(sfxId, channel, 0, 31);

        CHECK_EQ(audioState->_sfxChannels[0].main_sfx.sfx, sfxId);
    }
    SUBCASE("api_sfx() with -1 channel finds first available") {
        audio->api_sfx(1, 0, 0, 31);
        audio->api_sfx(2, 1, 0, 31);
        audio->api_sfx(5, -1, 0, 31);


        CHECK_EQ(audioState->_sfxChannels[2].main_sfx.sfx, 5);
    }
    SUBCASE("api_sfx() with -2 channel stops the sfx on any channel") {
        audio->api_sfx(1, 0, 0, 31);
        audio->api_sfx(10, 1, 0, 31);
        audio->api_sfx(20, 2, 0, 31);
        audio->api_sfx(1, 3, 0, 31);
        audio->api_sfx(1, -2, 0, 31);


        CHECK_EQ(audioState->_sfxChannels[0].main_sfx.sfx, -1);
        CHECK_EQ(audioState->_sfxChannels[1].main_sfx.sfx, 10);
        CHECK_EQ(audioState->_sfxChannels[2].main_sfx.sfx, 20);
        CHECK_EQ(audioState->_sfxChannels[3].main_sfx.sfx, -1);
    }
    SUBCASE("api_sfx() -2 sfx id stops looping") {
        audioState->_sfxChannels[3].can_loop = true;

        audio->api_sfx(-2, 3, 0, 31);

        CHECK_EQ(audioState->_sfxChannels[3].can_loop, false);
    }
    SUBCASE("api_music sets music pattern"){
        audio->api_music(14, 0, 0);

        CHECK_EQ(audioState->_musicChannel.pattern, 14);
    }
    SUBCASE("api_music sets sfx channels"){
        picoRam.songs[3].data[0]=9;
        picoRam.songs[3].data[1]=10;
        picoRam.songs[3].data[2]=11;
        picoRam.songs[3].data[3]=12;
        audio->api_music(3, 0, 0);
        CHECK_EQ(audioState->_sfxChannels[0].main_sfx.sfx, 9);
        CHECK_EQ(audioState->_sfxChannels[1].main_sfx.sfx, 10);
        CHECK_EQ(audioState->_sfxChannels[2].main_sfx.sfx, 11);
        CHECK_EQ(audioState->_sfxChannels[3].main_sfx.sfx, 12);
    }

    // Note: The master channel tests have been removed as the new implementation
    // no longer uses a master field. The music system now uses pattern-based
    // length calculation instead of tracking a master channel.

    SUBCASE("bass loop effect"){
      Cart* cart = new Cart("songtest.p8", "carts");
      memcpy(&picoRam.data[0], &cart->CartRom.data[0], sizeof(cart->CartRom));
      audio->api_music(41, 0, 0xf);

      // get 20 seconds of audio
      std::stringbuf buffer;
      std::iostream os (&buffer);  // associate stream buffer to stream

      int16_t samples[22050];
      for (int chunk = 0; chunk < 20; chunk++) {
        audio->FillMonoAudioBuffer(samples, 0, 22050);
        for (int i = 0; i < 22050; i++) {
          os.write(reinterpret_cast<char *>(&samples[i]), sizeof(int16_t));
        }
      }
      write_wav(&os, "bass.wav");
      delete cart;
    }

}

TEST_CASE("fixed note cache survives fills and invalidates on SFX RAM writes") {
    PicoRam ram;
    ram.Reset();
    Audio audio(&ram);

    ram.sfx[0].notes[0].setKey(24);
    ram.sfx[0].notes[0].setWaveform(3);
    ram.sfx[0].notes[0].setVolume(7);
    ram.sfx[0].speed = 255;
    audio.api_sfx(0, 0, 0, 31);

    uint32_t sample = 0;
    audio.FillAudioBufferFixed(&sample, 0, 1);
    sfx_note_cache &cache =
        audio.getAudioStateFixed()->_sfxChannels[0].main_sfx.note_cache;
    REQUIRE(cache.valid);
    CHECK_EQ(cache.sfx, 0);

    // Catch-up fills run without Lua between them; the memo should remain hot.
    audio.FillAudioBufferFixed(&sample, 0, 1);
    CHECK(cache.valid);

    // Writes outside SFX memory are free; writes touching the cached SFX
    // invalidate it before the next fill can observe stale note data.
    audio.notifyMemoryWrite(0x2000, 4);
    CHECK(cache.valid);
    audio.notifyMemoryWrite(0x3200, 1);
    CHECK_FALSE(cache.valid);
}

TEST_CASE("ld45 noise color matches real PICO-8 reference") {
    PicoRam ram;
    ram.Reset();
    Audio audio(&ram);

    // ld45's title pattern is only SFX 1: a quiet, low-pitch noise note
    // repeated across the pattern. PICO-8 changes the noise pole with note
    // volume as well as pitch. Treating volume 2 like volume 7 is heard as
    // broadband hiss even when playback never underruns.
    for (int note = 0; note < 32; ++note) {
        ram.sfx[1].notes[note].setKey(1);
        ram.sfx[1].notes[note].setWaveform(6);
        ram.sfx[1].notes[note].setVolume(2);
    }
    ram.sfx[1].speed = 5;
    audio.api_sfx(1, 0, 0, 31);

    std::srand(0x1234567);
    z8::synth::seed_noise_fixed(0x1234567);
    constexpr size_t sampleCount = 22050;
    static uint32_t floatSamples[sampleCount];
    static uint32_t fixedSamples[sampleCount];
    audio.FillAudioBuffer(floatSamples, 0, sampleCount);
    audio.FillAudioBufferFixed(fixedSamples, 0, sampleCount);

    struct NoiseStats {
        double rms;
        double lag1;
        double deltaOverRms;
    };
    auto stats = [](uint32_t const *samples) {
        // Ignore the short note-on crossfade; the reference captures likewise
        // measure the stationary middle of the note.
        constexpr size_t begin = 256;
        double energy = 0.0;
        double priorEnergy = 0.0;
        double lagProduct = 0.0;
        double deltaEnergy = 0.0;
        for (size_t i = begin; i < sampleCount; ++i) {
            double const value = (int16_t)(samples[i] & 0xffff);
            energy += value * value;
            if (i > begin) {
                double const prior = (int16_t)(samples[i - 1] & 0xffff);
                priorEnergy += prior * prior;
                lagProduct += value * prior;
                double const delta = value - prior;
                deltaEnergy += delta * delta;
            }
        }
        size_t const count = sampleCount - begin;
        double const rms = std::sqrt(energy / count);
        return NoiseStats{
            rms,
            lagProduct / priorEnergy,
            std::sqrt(deltaEnergy / (count - 1)) / rms,
        };
    };

    NoiseStats const floatStats = stats(floatSamples);
    NoiseStats const fixedStats = stats(fixedSamples);
    MESSAGE("ld45 reference color: float lag1=", floatStats.lag1,
            " delta/rms=", floatStats.deltaOverRms,
            " fixed lag1=", fixedStats.lag1,
            " delta/rms=", fixedStats.deltaOverRms,
            " fixed rms=", fixedStats.rms);

    // Four native 22050 Hz PICO-8 0.2.7 captures (SFX 1 and equivalent
    // generated carts) measured lag1 0.98789..0.98878 and delta/rms
    // 0.1496..0.1559. These normalized color metrics are independent of the
    // host volume setting and PRNG phase.
    constexpr double referenceLag1 = 0.9883;
    constexpr double referenceDeltaOverRms = 0.1530;
    CHECK(std::abs(floatStats.lag1 - referenceLag1) < 0.004);
    CHECK(std::abs(fixedStats.lag1 - referenceLag1) < 0.004);
    CHECK(std::abs(floatStats.deltaOverRms - referenceDeltaOverRms) < 0.015);
    CHECK(std::abs(fixedStats.deltaOverRms - referenceDeltaOverRms) < 0.015);

    // PICO-8 measured about 1785 RMS at sound volume 256. FAKE-08's default
    // per-channel master is 0.5, so its corresponding target is about 893.
    CHECK(fixedStats.rms > 800.0);
    CHECK(fixedStats.rms < 980.0);
}

// Validates the fixed-point synth rewrite (Audio::FillAudioBufferFixed and
// friends -- see fixedpoint.h) against the existing float engine before it's
// used as the reference for a future hand-written RSP synth ucode. Drives
// both engines from the same Audio object via a single api_music() call (the
// public trigger API mutates _audioState and _audioStateFixed in lockstep --
// see Audio.h), then diffs FillAudioBuffer's output against
// FillAudioBufferFixed's sample-for-sample.
//
// Window is deliberately short (1 second). Q16.16 only has ~16 bits of
// *relative* precision for a phase increment like freq/samplerate (e.g.
// ~0.0033 cycles/sample for a ~73Hz note), so key_to_freq_fixed's LUT
// quantization puts the per-sample phi advance a fraction of a percent off
// from the float path's -- and since phi is a running accumulator that's
// never fully re-synced to the float path (only fixed16_frac'd to bound its
// magnitude), that fraction-of-a-percent compounds every sample. Measured:
// rms diff grows from ~920 at 1s to ~1600 at 2s to ~4800+ at 10s, consistent
// with the two waveforms simply drifting out of phase and decorrelating --
// not a translation bug. A real RSP ucode built on Q16.16 phase would drift
// the same way, so this is a property of the format, not this test's bug to
// fix; comparing over a long window would just measure decorrelation.
TEST_CASE("fixed-point audio oracle matches float engine") {
    PicoRam picoRam;
    picoRam.Reset();
    Audio* audio = new Audio(&picoRam);

    Cart* cart = new Cart("songtest.p8", "carts");
    memcpy(&picoRam.data[0], &cart->CartRom.data[0], sizeof(cart->CartRom));
    audio->api_music(41, 0, 0xf);

    const int seconds = 1;
    const int num_samples = 22050;

    static uint32_t float_buf[num_samples];
    static uint32_t fixed_buf[num_samples];

    int64_t sum_abs_diff = 0;
    int64_t sum_sq_diff = 0;
    int max_abs_diff = 0;
    int64_t total = 0;

    for (int chunk = 0; chunk < seconds; chunk++) {
        audio->FillAudioBuffer(float_buf, 0, num_samples);
        audio->FillAudioBufferFixed(fixed_buf, 0, num_samples);

        for (int i = 0; i < num_samples; i++) {
            int16_t f = (int16_t)(float_buf[i] & 0xffff);
            int16_t x = (int16_t)(fixed_buf[i] & 0xffff);
            int diff = std::abs((int)f - (int)x);
            sum_abs_diff += diff;
            sum_sq_diff += (int64_t)diff * diff;
            if (diff > max_abs_diff) max_abs_diff = diff;
            total++;
        }
    }

    double mean_abs_diff = (double)sum_abs_diff / total;
    double rms_diff = std::sqrt((double)sum_sq_diff / total);

    MESSAGE("fixed-point oracle: max abs diff = ", max_abs_diff,
            ", mean abs diff = ", mean_abs_diff,
            ", rms diff = ", rms_diff, " (full scale = 32767)");

    // Tolerances are loose relative to full scale (32767) and to the
    // measured baseline (~920 rms / ~4900 max over this same window): this
    // is a parallel fixed-point re-implementation of the whole synth
    // pipeline, not a bit-identical port, so some per-sample drift is
    // expected (see comment above) -- this catches algorithmic divergence,
    // not inherent fixed-point rounding/drift noise.
    CHECK(rms_diff < 1300.0);
    CHECK(max_abs_diff < 7000);

    delete cart;
    delete audio;
}

// PHASER's second oscillator runs at a slightly detuned frequency, and the
// difference sets an audible beat rate. Those beat rates were measured off real
// PICO-8 0.2.7 at all 64 sfx pitches (see the table and derivation in
// source/synth.cpp), and every one of them landed on an exact integer multiple
// of 22050/65536 Hz -- one LSB of a 16-bit phase accumulator at PICO-8's mix
// rate.
//
// That gives this test an unusually clean expectation. If the beat rate is
// q * 22050/65536 Hz, then the beat *period* is 65536/q samples -- the note
// frequency cancels out entirely, so one formula covers every key. This
// measures the period back out of the rendered waveform, which is what makes it
// a real check on the synth rather than a restatement of the table: nothing here
// consults phaser_ratio, it just renders audio and times the envelope.
//
// The window length is deliberately a fixed sample count rather than a multiple
// of the expected period, so the measurement can't be accused of being handed
// its own answer.
namespace
{
    // Beat period in samples, recovered from the amplitude envelope of a
    // rendered PHASER note.
    //
    // The envelope is a block-max of |sample|, which works because the carrier
    // is orders of magnitude faster than the beat. Summing two triangles of
    // amplitude 2 and 1 makes that envelope a clean triangle wave in relative
    // phase, running from 3/6 at perfect alignment down to 1/6 at anti-phase and
    // back, so there is exactly one downward midpoint crossing per beat.
    //
    // Two details are load-bearing, both found by measuring rather than
    // guessing. The block has to span *two* carrier periods, not one: at the top
    // of the range the carrier is only ~8.9 samples long, and a one-period block
    // samples it too sparsely to catch its true peak, which aliases into a fast
    // ripple on the envelope. And the crossing detector needs hysteresis, since
    // whatever ripple survives sits right where the threshold is and a bare
    // comparison then counts a single beat two or three times. With a 5-tap
    // smooth and a +/-25%-of-range Schmitt trigger this recovers every key's
    // period to better than 0.25%.
    double measure_phaser_beat_period(int key, bool use_fixed)
    {
        double const freq = 440.0 * std::pow(2.0, (key - 33) / 12.0);
        int const window = std::max(8, (int)std::lround(2.0 * 22050.0 / freq));
        int const num_samples = 160000;

        std::vector<double> env;
        env.reserve(num_samples / window + 1);

        z8::synth_param fp;
        z8::fixed_synth_param xp;
        fp.instrument = xp.instrument = z8::synth::INST_PHASER;
        fp.key = xp.key = (uint8_t)key;

        double const dphi = freq / 22050.0;
        fixed16_t const dphi_fixed = fixed16_div_int(fixed16_from_float((float)freq), 22050);

        double block_peak = 0.0;
        for (int i = 0; i < num_samples; i++)
        {
            double sample;
            if (use_fixed)
            {
                xp.phi = xp.phi + dphi_fixed;
                sample = fixed16_to_float(z8::synth::waveform_fixed(xp));
            }
            else
            {
                fp.phi = (float)(fp.phi + dphi);
                sample = z8::synth::waveform(fp);
            }

            block_peak = std::max(block_peak, std::fabs(sample));
            if ((i + 1) % window == 0)
            {
                env.push_back(block_peak);
                block_peak = 0.0;
            }
        }

        // Knock down what residual carrier-aliasing ripple is left, so the
        // threshold below only ever sees the beat.
        int const kSmooth = 5;
        std::vector<double> smoothed(env.size());
        for (size_t i = 0; i < env.size(); i++)
        {
            size_t const a = i >= (size_t)(kSmooth / 2) ? i - kSmooth / 2 : 0;
            size_t const b = std::min(env.size(), i + kSmooth / 2 + 1);
            double sum = 0.0;
            for (size_t j = a; j < b; j++) sum += env[j];
            smoothed[i] = sum / (double)(b - a);
        }

        // Skip the first few blocks: the envelope's leading edge starts mid-beat
        // and the smoothing window is one-sided there.
        size_t const skip = 3;
        REQUIRE(smoothed.size() > skip + 8);
        double lo = smoothed[skip], hi = smoothed[skip];
        for (size_t i = skip; i < smoothed.size(); i++)
        {
            lo = std::min(lo, smoothed[i]);
            hi = std::max(hi, smoothed[i]);
        }
        REQUIRE(hi > lo * 1.2); // there must actually be a beat to measure

        double const mid = 0.5 * (lo + hi);
        double const hyst = 0.25 * (hi - lo);
        std::vector<size_t> crossings;
        int state = 0; // +1 above the upper rail, -1 below the lower rail
        for (size_t i = skip; i < smoothed.size(); i++)
        {
            if (smoothed[i] > mid + hyst)
            {
                state = 1;
            }
            else if (smoothed[i] < mid - hyst)
            {
                if (state == 1) crossings.push_back(i);
                state = -1;
            }
        }

        REQUIRE(crossings.size() >= 3);
        double const span = (double)(crossings.back() - crossings.front());
        return span / (double)(crossings.size() - 1) * (double)window;
    }
}

TEST_CASE("PHASER beat rate matches PICO-8 measurements") {
    // (key, beat rate in phase-accumulator LSBs) taken from the measured table,
    // spanning the whole pitch range. Key 4 is included deliberately: it is
    // where the previous three-anchor interpolation was worst, predicting a beat
    // ~24% too fast, so this case is what would have caught it.
    struct { int key; int q; } const cases[] = {
        { 0, 2}, { 4, 2}, {12, 4}, {24, 7}, {36, 13}, {48, 25}, {60, 49}, {63, 58},
    };

    for (auto const &c : cases)
    {
        double const expected = 65536.0 / c.q;

        double const got_float = measure_phaser_beat_period(c.key, false);
        double const err_float = 100.0 * (got_float - expected) / expected;
        MESSAGE("key ", c.key, " q=", c.q, ": expected ", expected,
                " samples/beat, float engine measured ", got_float,
                " (", err_float, "%)");
        // Measured worst case across these keys is 0.24%, so 1% is ~4x margin
        // for the estimator itself while still being tight enough to fail on a
        // real regression: the previous implementation missed by 19.6% here.
        CHECK(std::fabs(err_float) < 1.0);

        double const got_fixed = measure_phaser_beat_period(c.key, true);
        double const err_fixed = 100.0 * (got_fixed - expected) / expected;
        MESSAGE("key ", c.key, " q=", c.q, ": fixed engine measured ",
                got_fixed, " (", err_fixed, "%)");
        // Looser than the float path, and for a reason worth stating: the
        // fixed engine's per-sample phase increment is itself quantized to
        // Q16.16, which at low keys is a ~0.2% error in the carrier and so a
        // ~0.2% error in the beat derived from it. Real PICO-8 quantizes its
        // increment the same way -- that is where this whole LSB grid came
        // from -- so this is agreement in kind, not a tolerance fudge.
        CHECK(std::fabs(err_fixed) < 2.0);
    }
}

// A byte-exact lock on the fixed-point engine's rendered output.
//
// The N64 runs this engine -- vm.cpp routes its fill through
// FillAudioBufferFixed -- and its per-sample cost is being cut down. Every one
// of those cuts claims to leave the samples untouched, and that is a claim only
// an exact oracle can settle. The fixed-vs-float test above cannot: its
// tolerances are wide enough to hide a real change, and it renders one song in
// one configuration.
//
// The matrix also closes a coverage hole. Before this, most of the eight sfx
// effects and neither filter stage had any test at all, so a rewrite could have
// broken them without a single assertion failing.
namespace {

// FNV-1a over the packed stereo words. It folds each word in by byte
// significance rather than by memory order, so the expected values below are
// the same on a big-endian host and test/bigendian.sh covers this file too.
uint32_t audio_fixture_checksum(uint32_t const *buf, size_t count) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < count; ++i) {
        for (int shift = 0; shift < 32; shift += 8) {
            h ^= (buf[i] >> shift) & 0xFFu;
            h *= 16777619u;
        }
    }
    return h;
}

struct AudioFixture {
    char const *name;
    uint8_t waveform;    // z8::synth::INST_*, or the target sfx when custom
    uint8_t effect;      // 0..7
    uint8_t volume;      // 0..7; 0 is deliberately included
    uint8_t speed;       // sfx speed; small values keep note changes frequent
    uint8_t sfxFilters;  // sfx filter byte: reverb is /24 % 3, dampen is /72 % 3
    uint8_t halfRate;    // hwState audio registers
    uint8_t reverb;
    uint8_t distort;
    uint8_t lowpass;
    bool    custom;      // notes point at sfx `waveform` as a custom instrument
    int     channels;    // how many of the four channels are driven
    uint32_t expected;
    // Defaulted so the rows above stay as they are. These exist to reach the
    // states a steady playing note never does: a channel going quiet part way
    // through, a channel starting from quiet, and a paused machine.
    int  length = 32;        // notes handed to api_sfx; 1 ends almost at once
    bool startLate = false;  // trigger between the two fills, not before them
    bool pause = false;      // soundPauseState, which gates the state machine
    bool music = false;      // drive via api_music instead of api_sfx
    bool loopSfx = false;    // give the sfx real loop points
    int  fillLen = 448;      // samples per fill; 448 is what the N64 asks for
    int  fills = 2;          // how many buffers to render back to back
};

// Fills sfx `index` with 32 notes. The keys walk in fourths so consecutive
// notes are always a large jump, which is what forces the engine's
// harsh-change fade path to run between every note rather than never.
void build_test_sfx(PicoRam &ram, int index, uint8_t waveform, uint8_t effect,
                    uint8_t volume, uint8_t speed, uint8_t filters, bool custom,
                    bool loopSfx = false) {
    for (int i = 0; i < 32; ++i) {
        note &n = ram.sfx[index].notes[i];
        n.setKey((uint8_t)(24 + (i * 5) % 40));
        n.setWaveform(waveform);
        n.setVolume(volume);
        n.setEffect(effect);
        n.setCustom(custom ? 1 : 0);
    }
    ram.sfx[index].speed = speed;
    ram.sfx[index].filters = filters;
    // A loop range of zero disables looping, which is what every fixture used
    // to get -- leaving the engine's loop-wrap branch unexercised. The range has
    // to be tiny and the speed low, or the wrap point sits beyond the end of the
    // rendered window and the fixture proves nothing: at speed 1 a note lasts
    // 183 samples, so ending the loop at note 2 wraps twice inside two fills.
    ram.sfx[index].loopRangeStart = 0;
    ram.sfx[index].loopRangeEnd = loopSfx ? 2 : 0;
}

uint32_t render_audio_fixture(AudioFixture const &f, std::vector<uint32_t> &buf) {
    PicoRam ram;
    ram.Reset();

    // Noise draws from a PRNG whose state outlives a fill, so it has to be put
    // back or fixture N's samples depend on fixtures 0..N-1.
    z8::synth::seed_noise_fixed(0x1234567u);
    ram.hwState.rngState[0] = 0x0d15ea5eu;
    ram.hwState.rngState[1] = 0x0badf00du;

    ram.hwState.half_rate = f.halfRate;
    ram.hwState.reverb    = f.reverb;
    ram.hwState.distort   = f.distort;
    ram.hwState.lowpass   = f.lowpass;

    build_test_sfx(ram, 0, f.waveform, f.effect, f.volume, f.speed, f.sfxFilters,
                   f.custom, f.loopSfx);
    // The custom-instrument target, and the material for channels 1..3. A
    // different waveform and speed each, so a bug that crosses two channels'
    // state cannot hide behind identical output.
    build_test_sfx(ram, 1, z8::synth::INST_SQUARE, 1, 5, 8, 0, false);
    build_test_sfx(ram, 2, z8::synth::INST_SAW, 3, 6, 6, 24, false);
    build_test_sfx(ram, 3, z8::synth::INST_PULSE, 5, 4, 11, 72, false);

    // Pattern 0 plays sfx 0..3 on the four channels with no start/loop/stop
    // flag set. Only the music fixtures reach it, but it is cheap to always
    // define so the music path has something coherent to play.
    ram.songs[0].data[0] = 0;
    ram.songs[0].data[1] = 1;
    ram.songs[0].data[2] = 2;
    ram.songs[0].data[3] = 3;

    ram.drawState.soundPauseState = f.pause ? 1 : 0;

    Audio audio(&ram);
    audio.resetAudioState();
    // api_music is the only way to reach the music clock, the per-channel music
    // pickup, and the "channel 0 drives the clock" arm of the fill's idle test.
    auto trigger = [&]() {
        if (f.music) {
            audio.api_music(0, 0, 0);
        } else {
            for (int c = 0; c < f.channels; ++c) {
                audio.api_sfx(c, c, 0, f.length);
            }
        }
    };
    if (!f.startLate) trigger();

    // More than one fill, always: the state that carries between fills -- the
    // reverb ring taps, the note memo, last_synth -- only starts mattering once
    // a fill has to resume where the last one stopped. A few fixtures ask for
    // many more, to reach things that need seconds of audio rather than
    // milliseconds.
    size_t const len = (size_t)f.fillLen;
    REQUIRE(f.fills >= 2);
    buf.assign(len * (size_t)f.fills, 0u);
    audio.FillAudioBufferFixed(buf.data(), 0, len);
    // The first fill therefore renders four idle channels, and the second has
    // to bring one back to life from that state.
    if (f.startLate) trigger();
    for (int i = 1; i < f.fills; ++i) {
        audio.FillAudioBufferFixed(buf.data() + len * (size_t)i, 0, len);
    }
    return audio_fixture_checksum(buf.data(), buf.size());
}

}  // namespace

TEST_CASE("fixed-point audio output is byte-for-byte stable") {
    // 896 words = two 448-sample fills, which is exactly the buffer size the
    // N64 runs (libdragon's CALC_BUFFER at 22050Hz), so the chunking this
    // exercises is the chunking that ships.
    std::vector<uint32_t> buf(896);

    // clang-format off
    static const AudioFixture fixtures[] = {
      // name                    wav eff vol spd filt half rev dist low cust ch  expected
        {"triangle",               0,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x3075fc41},
        {"tilted saw",             1,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xc189d841},
        {"saw",                    2,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xc7d5f939},
        {"square",                 3,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x42593fe1},
        {"pulse",                  4,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x74bce345},
        {"organ",                  5,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x7c560799},
        {"noise",                  6,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x27f3d535},
        {"phaser",                 7,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x451f9409},
        {"effect slide",           0,  1,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x04bfe5cd},
        {"effect vibrato",         0,  2,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xa2254459},
        {"effect drop",            0,  3,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x5664d2f9},
        {"effect fade in",         0,  4,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xc3467d45},
        {"effect fade out",        0,  5,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xdcb3b541},
        {"effect arp fast",        0,  6,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xf20cbca9},
        {"effect arp slow",        0,  7,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x5bfc2a65},
        {"sfx reverb stage 1",     0,  0,  5,  4,  24,   0,  0,  0,  0, false, 1, 0x73ed6469},
        {"sfx reverb stage 2",     0,  0,  5,  4,  48,   0,  0,  0,  0, false, 1, 0xc4333851},
        {"sfx dampen stage 1",     0,  0,  5,  4,  72,   0,  0,  0,  0, false, 1, 0xf0b0c529},
        {"sfx dampen stage 2",     0,  0,  5,  4, 144,   0,  0,  0,  0, false, 1, 0xabee4aad},
        {"sfx reverb and dampen",  0,  0,  5,  4,  96,   0,  0,  0,  0, false, 1, 0x11aca491},
        // Which hardware bit reaches which tap is not obvious and these two were
        // named backwards at first. Bit 4 of the reverb register forces stage 1,
        // which reads the SHORT tap 366 samples back; bit 0 forces stage 2, which
        // reads the LONG tap 732 samples back. Their checksums equal the two
        // sfx-driven fixtures above because both routes end up setting the same
        // pair of enables, which is the cross-check, not a redundancy.
        {"hw reverb long tap",     0,  0,  5,  4,   0,   0,  1,  0,  0, false, 1, 0xc4333851},
        {"hw reverb short tap",    0,  0,  5,  4,   0,   0, 16,  0,  0, false, 1, 0x73ed6469},
        {"hw lowpass stage 1",     0,  0,  5,  4,   0,   0,  0,  0, 16, false, 1, 0x85984499},
        {"hw lowpass stage 2",     0,  0,  5,  4,   0,   0,  0,  0,  1, false, 1, 0x86308e85},
        {"hw distort",             0,  0,  5,  4,   0,   0,  0,  1,  0, false, 1, 0x99fa4385},
        {"hw half rate",           0,  0,  5,  4,   0,  17,  0,  0,  0, false, 1, 0xce13fc61},
        {"custom instrument",      1,  0,  5,  4,   0,   0,  0,  0,  0,  true, 1, 0x8955175d},
        {"silent, volume zero",    0,  0,  0,  4,   0,   0,  0,  0,  0, false, 1, 0x85d575c5},
        {"speed one",              0,  0,  5,  1,   0,   0,  0,  0,  0, false, 1, 0x2721b3b1},
        {"slow speed",             0,  0,  5, 32,   0,   0,  0,  0,  0, false, 1, 0x1782d1b5},
        {"four channels",          0,  0,  5,  4,   0,   0,  0,  0,  0, false, 4, 0x1fb395f1},
        {"four channels, all fx",  0,  2,  5,  4,  96,  17, 17,  2, 17, false, 4, 0xca6bc53d},
        // The states a steady note never reaches. Without these the idle fast
        // path in FillAudioBufferFixed is only ever entered by channels that
        // were silent from the first sample, and the two transitions across it
        // -- falling quiet, and coming back -- go unchecked.
        {"one note, then silence",  0,  0,  5,  1,   0,   0,  0,  0,  0, false, 1, 0xd9e8b2f5, 1},
        // The sfx filter byte stops applying the instant the note ends, so it
        // cannot test a silent channel's reverb tail. The hardware register can:
        // it stays forced on while the channel is idle, and the tap it reads is
        // 366 samples behind, so it is still pulling the finished note out of
        // the ring long after the channel went quiet.
        // One of these per forced pass, and all four are needed. The idle fast
        // path resolves the four enables straight from the hardware register, and
        // a fixture can only catch a break in that if the channel has a LIVE
        // signal to be wrong about: the reverb rows need the finished note still
        // sitting in the ring, and the lowpass rows need the biquads still
        // ringing out. Zeroing all four multipliers in the fast path failed only
        // one fixture before these were added, so three of the four enables had
        // no test that could catch them being ignored entirely.
        {"one note then silence, hw reverb short",
                                    0,  0,  5,  1,   0,   0, 16,  0,  0, false, 1, 0x0555a54d, 1},
        {"one note then silence, hw reverb long",
                                    0,  0,  5,  1,   0,   0,  1,  0,  0, false, 1, 0x59fb9aa9, 1},
        {"one note then silence, hw lowpass 1",
                                    0,  0,  5,  1,   0,   0,  0,  0, 16, false, 1, 0x0a3a3c91, 1},
        {"one note then silence, hw lowpass 2",
                                    0,  0,  5,  1,   0,   0,  0,  0,  1, false, 1, 0x2e39ca19, 1},
        // These two only assert that a channel which never played stays silent.
        // Kept because that is worth asserting, but they cannot distinguish a
        // correct forced pass from a broken one -- the ring is all zeros, so any
        // multiplier yields zero. The four rows above are what actually test it.
        {"all idle, hw reverb forced",
                                    0,  0,  5,  4,   0,   0, 16,  0,  0, false, 0, 0x85d575c5},
        {"all idle, hw lowpass forced",
                                    0,  0,  5,  4,   0,   0,  0,  0, 17, false, 0, 0x85d575c5},
        {"four notes end together", 0,  0,  5,  1,   0,   0,  0,  0,  0, false, 4, 0x4a0fa81d, 1},
        {"starts after a silent fill",
                                    0,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x22acb475, 32, true},
        {"starts after silence, reverb",
                                    0,  0,  5,  4,  24,   0,  0,  0,  0, false, 1, 0x0b1e35f5, 32, true},
        {"paused machine",          0,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0x85d575c5, 32, false, true},
        // api_music is the only route to the music clock, the per-channel music
        // pickup, and the "channel 0 drives the clock" arm of the fill's idle
        // test -- all three had no coverage at all before this.
        //                        wav eff vol spd filt half rev dist low cust ch  expected     len  late   pause  music
        {"music pattern",           0,  0,  5,  4,   0,   0,  0,  0,  0, false, 0, 0x1fb395f1,           32, false, false, true},
        {"music pattern, all fx",   0,  0,  5,  4,   0,   0, 17,  2, 17, false, 0, 0x1a1781b5,           32, false, false, true},
        {"music starts after a silent fill",
                                    0,  0,  5,  4,   0,   0,  0,  0,  0, false, 0, 0x6035de85,           32, true,  false, true},
        // Loop points, so the engine's loop-wrap branch runs at all. Speed 1 is
        // load-bearing: at speed 4 the wrap point falls past the end of the
        // window and this rendered identically to the plain triangle fixture.
        {"looping sfx",             0,  0,  5,  1,   0,   0,  0,  0,  0, false, 1, 0x39221889,           32, false, false, false, true},
        // 440 is not a multiple of the 32-sample chunk the fill works in, so the
        // last chunk of each buffer is a partial one. Every other fixture uses
        // 448, which divides exactly and never takes that branch.
        {"partial final chunk",     0,  0,  5,  4,   0,   0,  0,  0,  0, false, 1, 0xdf620dd5,           32, false, false, false, false, 440},
        // Twenty buffers of music, long enough for channel 0's own sfx to run out
        // (32 notes at speed 1 is about 5,856 samples) while the pattern keeps
        // playing on the others. That is a state no other fixture reaches.
        //
        // It was added to try to cover the fill's channel-0 term, and it does
        // not: deleting that term leaves this checksum unchanged, because the
        // music clock advances outside the branch the term guards. The term is
        // redundant, and no fixture here can prove otherwise -- see the note on
        // it in FillAudioBufferFixed.
        {"music, channel 0 sfx ends",
                                    0,  0,  5,  1,   0,   0,  0,  0,  0, false, 0, 0x7f610a15,                    32, false, false, true, false, 448, 20},
    };
    // clang-format on

    for (AudioFixture const &f : fixtures) {
        uint32_t const actual = render_audio_fixture(f, buf);
        // Printed on every run so a deliberate regeneration is a copy/paste
        // rather than a guess, and so a failure names the fixture.
        MESSAGE("fixture \"", f.name, "\" checksum 0x", std::hex, actual, std::dec);
        CHECK_MESSAGE(actual == f.expected, "fixture \"", f.name, "\" changed");
    }
}
