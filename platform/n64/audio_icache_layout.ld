/*
 * Shipping contract for the replay-swept fixed-point audio I-cache color.
 *
 * The VR4300 I$ is 16 KiB and direct mapped.  Source/toolchain growth ahead
 * of these symbols can silently turn the measured 9,696-byte color back
 * into a conflict, so fail the link instead of shipping an unprofiled phase.
 * Explicit sweep and observer builds bypass this contract in the Makefile.
 */
ASSERT((_ZN5Audio22update_sfx_state_fixedER15sfx_state_fixedRN2z817fixed_synth_paramEllbbbl & 0x3fff) == 0x0840,
       "audio state update I-cache color changed; re-profile, do not normalize");
ASSERT((n64_audio_arp_layout_pad & 0x3fff) == 0x07a0,
       "audio arp spacer moved; re-profile, do not normalize");
ASSERT((_ZN5Audio24advance_steady_sfx_fixedER15sfx_state_fixedRN2z817fixed_synth_paramEb & 0x3fff) == 0x0e20,
       "audio steady-state helper I-cache color changed; re-profile, do not normalize");
ASSERT((_ZN5Audio20FillAudioBufferFixedEPvjj & 0x3fff) == 0x0f00,
       "audio fill I-cache color changed; re-profile, do not normalize");
ASSERT((_ZN5Audio22get_synth_sample_fixedERN2z817fixed_synth_paramEl & 0x3fff) == 0x0b00,
       "audio synth helper I-cache color changed; re-profile, do not normalize");
ASSERT((n64_audio_detune_layout_pad & 0x3fff) == 0x0e00,
       "audio detune spacer moved; re-profile, do not normalize");
ASSERT((_ZN2z85synth14waveform_fixedERNS_17fixed_synth_paramE & 0x3fff) == 0x34c0,
       "audio waveform I-cache color changed; re-profile, do not normalize");
ASSERT((n64_audio_icache_color_tail & 0x3fff) == 0x3a80,
       "audio fixed-window tail moved; re-profile, do not normalize");
ASSERT((n64_audio_icache_color_tail_end & 0x3fff) == 0x17b4,
       "audio fixed-window reservation changed; downstream code/data moved");
ASSERT((init_arp_cache & 0x3fff) == 0x17c0,
       "audio arp initializer moved; downstream code/data moved");
ASSERT((_Z10panic_hookP9lua_State & 0x3fff) == 0x18a0,
       "post-audio text moved; code/data layout is no longer matched");
