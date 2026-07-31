/*
 * Shipping contract for the replay-swept fixed-point audio I-cache color.
 *
 * The VR4300 I$ is 16 KiB and direct mapped.  Source/toolchain growth ahead
 * of these symbols can silently turn the measured 10,752-byte color back
 * into a conflict, so fail the link instead of shipping an unprofiled phase.
 * Explicit sweep and observer builds bypass this contract in the Makefile.
 */
ASSERT((_ZN5Audio20FillAudioBufferFixedEPvjj & 0x3fff) == 0x0de0,
       "audio fill I-cache color changed; re-profile, do not normalize");
ASSERT((_ZN5Audio22get_synth_sample_fixedERN2z817fixed_synth_paramEl & 0x3fff) == 0x0ac0,
       "audio synth helper I-cache color changed; re-profile, do not normalize");
ASSERT((_ZN2z85synth14waveform_fixedERNS_17fixed_synth_paramE & 0x3fff) == 0x34c0,
       "audio waveform I-cache color changed; re-profile, do not normalize");
ASSERT((n64_audio_icache_color_tail & 0x3fff) == 0x3d00,
       "audio fixed-window tail moved; re-profile, do not normalize");
