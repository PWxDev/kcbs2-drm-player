# Vendored Dream receiver

Source: https://github.com/wwek/dream at fddf0cc69d0085d864d35e43e761de76104cfb17.
Headless receiver subset; original author notices retained. See COPYING (GPL 2 or later), AUTHORS and UPSTREAM.txt. sources.cmake enumerates the compiled subset.

Local changes: attach externally owned IQ/PCM adapters in creceivedata.h and DataIO.h; release receiver parameters; per-instance FDK codec and audio superframe ownership in AudioSourceDecoder; FDK startup output capacity, stream-info validation and failure cleanup; Speex-only resampling without redundant 8 kHz LPF; resampling input consumption and residual buffering fixes; xHE superframe size/directory/payload validation and malformed-state cleanup. The upstream permissive fixed-header CRC recovery remains, as documented in the backend README.

The SDR++ adapter, worker/audio integration and experiment probes are local additions. No Qt GUI, sound device backend or network backend is required.

Further local correction: reverb/concealment now receives PCM vectors by reference; disabled-reverb mode preserves good frames and clears failed frames rather than replaying stale PCM. Variable-size xHE resampling preserves filter state.

Local xHE transport correction: discard incomplete initial access units on tune-in/recovery, retain spans, report extracted frame count rather than stale borders.

Local xHE audio integrity correction (2026-10-17): check audio-frame CRC-16 before FDK Fill; advance one lost-frame concealment step without feeding corrupt bytes; emit sized zero PCM with CRC-error status, and resample this silence to preserve filter/time progression. Correctly received xHE and AAC PCM are unchanged in before/after fixtures. See experiments/drm/crc_guard_20261017/.

Local mono PCM level correction (2026-10-17): duplicate native FDK mono samples into both output channels without the inherited division by two. Stereo channel mapping, codec error handling and user volume are unchanged. This intentionally raises mono playback by 6.0206 dB; resampling/headroom fixtures and sanitized mono/stereo conversion checks are recorded in experiments/drm/mono_level_audit_20261017/.

Local text reassembly correction (2026-10-25): reset stored segments by reference, concatenate only the declared message segment count, and compare repeated-segment lengths as well as bytes. Prevents stale suffixes and broken UTF-8 across rotating long/short messages. Production encoder/decoder CRC-path sanitizer regression and photo ordering are retained in experiments/drm/text_reassembly_20261025/.
